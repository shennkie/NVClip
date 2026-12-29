#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "video/capture_nvenc.h"

#include <windows.h>
#include <unknwn.h>
#include <inspectable.h>
#include <dwmapi.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>

#include <ffnvcodec/nvEncodeAPI.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <deque>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace nvclip {

namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kSurfacePoolSize = 8;
constexpr int64_t kZeroFrameFallbackUs = 2'000'000LL; // 2.0 seconds
constexpr int kForegroundPollIntervalMs = 1500;
constexpr uint32_t kNvidiaVendorId = 0x10DEu;

using PFN_NvEncodeAPICreateInstance = NVENCSTATUS(NVENCAPI*)(NV_ENCODE_API_FUNCTION_LIST*);
using PFN_NvEncodeAPIGetMaxSupportedVersion = NVENCSTATUS(NVENCAPI*)(uint32_t*);

std::wstring ToLowerWide(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t ch) {
        return static_cast<wchar_t>(std::towlower(ch));
    });
    return s;
}

bool IsIgnoredExecutable(const std::wstring& exe_lower) {
    static constexpr const wchar_t* kIgnoredExes[] = {
        L"explorer.exe",
        L"chrome.exe",
        L"msedge.exe",
        L"firefox.exe",
        L"brave.exe",
        L"opera.exe",
        L"vivaldi.exe",
        L"searchhost.exe",
        L"shellexperiencehost.exe",
        L"startmenuexperiencehost.exe",
        L"lockapp.exe",
    };
    for (const wchar_t* ignored : kIgnoredExes) {
        if (exe_lower == ignored) {
            return true;
        }
    }
    return false;
}

bool IsIgnoredWindowClass(const std::wstring& cls) {
    return cls == L"Shell_TrayWnd" ||
           cls == L"Shell_SecondaryTrayWnd" ||
           cls == L"Progman" ||
           cls == L"WorkerW" ||
           cls == L"DV2ControlHost" ||
           cls == L"Windows.UI.Core.CoreWindow";
}

bool QueryProcessDetails(DWORD pid, std::wstring& out_exe_name, bool& out_is_elevated) {
    out_exe_name.clear();
    out_is_elevated = false;

    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        if (GetLastError() == ERROR_ACCESS_DENIED) {
            out_is_elevated = true;
            return true;
        }
        return false;
    }

    wchar_t path_buf[1024]{};
    DWORD path_len = static_cast<DWORD>(std::size(path_buf));
    if (QueryFullProcessImageNameW(proc, 0, path_buf, &path_len) && path_len > 0) {
        std::wstring full_path(path_buf, path_len);
        const size_t slash = full_path.find_last_of(L"\\/");
        out_exe_name = (slash != std::wstring::npos) ? full_path.substr(slash + 1) : full_path;
    }

    HANDLE token = nullptr;
    if (OpenProcessToken(proc, TOKEN_QUERY, &token)) {
        TOKEN_ELEVATION elevation{};
        DWORD ret_len = 0;
        if (GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &ret_len)) {
            out_is_elevated = (elevation.TokenIsElevated != 0);
        }
        CloseHandle(token);
    } else if (GetLastError() == ERROR_ACCESS_DENIED) {
        out_is_elevated = true;
    }

    CloseHandle(proc);
    return true;
}

std::wstring GetWindowTitleWide(HWND hwnd) {
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) {
        return {};
    }
    std::wstring title(static_cast<size_t>(len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, title.data(), len + 1);
    if (copied <= 0) {
        return {};
    }
    title.resize(static_cast<size_t>(copied));
    return title;
}

std::wstring GetWindowClassWide(HWND hwnd) {
    wchar_t buf[256]{};
    const int copied = GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    if (copied <= 0) {
        return {};
    }
    return std::wstring(buf, static_cast<size_t>(copied));
}

bool IsCapturableWindowSize(HWND hwnd) {
    RECT rc{};
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc)))) {
        if (!GetWindowRect(hwnd, &rc)) {
            return false;
        }
    }
    const LONG w = rc.right - rc.left;
    const LONG h = rc.bottom - rc.top;
    return (w >= 64 && h >= 64);
}

bool IsForegroundInfoEqual(const ForegroundGameInfo& a, const ForegroundGameInfo& b) {
    return a.connected == b.connected &&
           a.process_id == b.process_id &&
           a.exe_name == b.exe_name &&
           a.window_title == b.window_title &&
           a.hwnd == b.hwnd &&
           a.is_elevated == b.is_elevated &&
           a.capture_mode == b.capture_mode;
}

GUID MapPresetToGuid(NvencPreset preset) {
    switch (preset) {
        case NvencPreset::P1: return NV_ENC_PRESET_P1_GUID;
        case NvencPreset::P2: return NV_ENC_PRESET_P2_GUID;
        case NvencPreset::P3: return NV_ENC_PRESET_P3_GUID;
        case NvencPreset::P4: return NV_ENC_PRESET_P4_GUID;
        case NvencPreset::P5: return NV_ENC_PRESET_P5_GUID;
        default:              return NV_ENC_PRESET_P3_GUID;
    }
}

bool IsDeviceLostHr(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED ||
           hr == DXGI_ERROR_DEVICE_RESET ||
           hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

std::string NvencStatusToString(NVENCSTATUS status) {
    switch (status) {
        case NV_ENC_SUCCESS:                      return "NV_ENC_SUCCESS";
        case NV_ENC_ERR_NO_ENCODE_DEVICE:         return "No NVIDIA encode device available";
        case NV_ENC_ERR_UNSUPPORTED_DEVICE:       return "GPU does not support this NVENC feature";
        case NV_ENC_ERR_INVALID_ENCODERDEVICE:    return "Invalid NVENC encoder device";
        case NV_ENC_ERR_INVALID_DEVICE:           return "Invalid D3D11 device passed to NVENC";
        case NV_ENC_ERR_DEVICE_NOT_EXIST:         return "D3D11 device lost or no longer exists";
        case NV_ENC_ERR_INVALID_PTR:              return "Invalid NVENC pointer";
        case NV_ENC_ERR_INVALID_EVENT:            return "Invalid NVENC event";
        case NV_ENC_ERR_INVALID_PARAM:            return "Invalid NVENC encoder parameter";
        case NV_ENC_ERR_INVALID_CALL:             return "Invalid NVENC call sequence";
        case NV_ENC_ERR_OUT_OF_MEMORY:            return "GPU ran out of memory for NVENC";
        case NV_ENC_ERR_ENCODER_NOT_INITIALIZED:  return "NVENC encoder not initialized";
        case NV_ENC_ERR_UNSUPPORTED_PARAM:        return "Unsupported NVENC parameter for this GPU";
        case NV_ENC_ERR_LOCK_BUSY:                return "NVENC buffer lock busy";
        case NV_ENC_ERR_NOT_ENOUGH_BUFFER:        return "Not enough NVENC buffer space";
        case NV_ENC_ERR_INVALID_VERSION:          return "NVIDIA driver NVENC API version mismatch (update driver to 570+)";
        case NV_ENC_ERR_MAP_FAILED:               return "Failed to map GPU texture into NVENC";
        case NV_ENC_ERR_NEED_MORE_INPUT:          return "NV_ENC_ERR_NEED_MORE_INPUT";
        case NV_ENC_ERR_ENCODER_BUSY:             return "NVENC encoder busy";
        case NV_ENC_ERR_INCOMPATIBLE_CLIENT_KEY:  return "Incompatible NVENC client key";
        case NV_ENC_ERR_UNIMPLEMENTED:            return "Unimplemented NVENC feature";
        case NV_ENC_ERR_RESOURCE_REGISTER_FAILED: return "Failed to register D3D11 NV12 surface with NVENC";
        case NV_ENC_ERR_RESOURCE_NOT_REGISTERED:  return "NVENC resource not registered";
        case NV_ENC_ERR_RESOURCE_NOT_MAPPED:      return "NVENC resource not mapped";
        default:                                  return "NVENC error code " + std::to_string(static_cast<int>(status));
    }
}

struct WinRtApartmentGuard {
    bool initialized = false;
    WinRtApartmentGuard() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            initialized = true;
        } catch (const winrt::hresult_error& e) {
            if (e.code() == RPC_E_CHANGED_MODE) {
                initialized = false;
            }
        }
    }
    ~WinRtApartmentGuard() {
        if (initialized) {
            winrt::uninit_apartment();
        }
    }
};

} // namespace

struct CaptureNvencPipeline::Impl {
    struct SurfaceSlot {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> vp_output_view;
        NV_ENC_REGISTERED_PTR registered_resource = nullptr;
        NV_ENC_INPUT_PTR mapped_resource = nullptr;
        NV_ENC_OUTPUT_PTR bitstream_buffer = nullptr;
        bool in_use = false;
        int64_t encode_start_qpc = 0;
    };

    // Callbacks (set once in Initialize)
    PacketCallback on_packet;
    StreamInfoCallback on_stream_info;
    ForegroundCallback on_foreground_changed;

    // Shared state protected by mutexes
    mutable std::mutex config_mutex;
    AppConfig config;
    NvencPreset active_preset = NvencPreset::P3;

    mutable std::mutex fg_mutex;
    ForegroundGameInfo foreground_info;

    mutable std::mutex stream_mutex;
    VideoStreamInfo stream_info;

    mutable std::mutex telemetry_mutex;
    RuntimeTelemetry telemetry;
    std::deque<int64_t> fps_window_us;

    mutable std::mutex error_mutex;
    std::string last_error;

    // Lifecycle & control atomics
    std::atomic<bool> initialized{false};
    std::atomic<bool> shutting_down{false};
    std::atomic<bool> running{false};
    std::atomic<bool> stop_capture_requested{false};
    std::atomic<bool> force_idr{false};
    std::atomic<bool> reconfigure_requested{false};
    std::atomic<bool> cursor_update_requested{false};
    std::atomic<bool> desktop_policy_changed{false};
    std::atomic<bool> target_changed{false};
    std::atomic<bool> capture_item_closed{false};

    // Foreground polling thread
    std::mutex fg_poll_mutex;
    std::condition_variable fg_poll_cv;
    std::thread fg_poll_thread;
    DWORD self_pid = 0;

    // Capture + Encode worker thread
    std::thread capture_thread;
    HANDLE wake_event = nullptr;
    HANDLE frame_arrived_event = nullptr;

    // Dedicated D3D11 + VideoProcessor resources (worker thread only)
    ComPtr<ID3D11Device> d3d_device;
    ComPtr<ID3D11DeviceContext> d3d_context;
    ComPtr<ID3D11VideoDevice> video_device;
    ComPtr<ID3D11VideoContext> video_context;
    ComPtr<ID3D11VideoContext1> video_context1;
    ComPtr<ID3D11VideoProcessorEnumerator> vp_enum;
    ComPtr<ID3D11VideoProcessor> video_processor;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrt_d3d_device{nullptr};

    uint32_t vp_src_w = 0;
    uint32_t vp_src_h = 0;
    uint32_t vp_dst_w = 0;
    uint32_t vp_dst_h = 0;

    // WGC capture state (worker thread only)
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem capture_item{nullptr};
    winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool frame_pool{nullptr};
    winrt::Windows::Graphics::Capture::GraphicsCaptureSession capture_session{nullptr};
    winrt::event_token frame_arrived_token{};
    winrt::event_token item_closed_token{};
    bool has_frame_arrived_token = false;
    bool has_item_closed_token = false;
    winrt::Windows::Graphics::SizeInt32 pool_size{0, 0};

    HWND active_hwnd = nullptr;
    HWND fallback_hwnd = nullptr;
    CaptureMode active_capture_mode = CaptureMode::Idle;
    int64_t session_start_us = 0;
    bool session_received_any_frame = false;

    // NVENC dynamic library & session (worker thread only)
    HMODULE nvenc_module = nullptr;
    NV_ENCODE_API_FUNCTION_LIST nvenc_fn{};
    void* encoder = nullptr;
    NV_ENC_INITIALIZE_PARAMS enc_init_params{};
    NV_ENC_CONFIG enc_config{};
    bool encoder_initialized = false;

    uint32_t enc_width = 0;
    uint32_t enc_height = 0;
    uint32_t enc_fps = 60;
    uint32_t enc_bitrate_kbps = 20000;
    NvencPreset enc_preset = NvencPreset::P3;
    int enc_bframes = 0;
    int max_supported_bframes = 0;

    std::array<SurfaceSlot, kSurfacePoolSize> surface_pool{};
    std::deque<size_t> pending_slots;
    std::deque<int64_t> pending_dts_pts;

    // Packet sequencing & pacing
    uint64_t gop_id = 0;
    uint64_t sequence_index = 0;
    uint32_t frame_idx = 0;
    int64_t last_input_pts_us = -1;
    int64_t last_output_dts_us = -1;
    int64_t last_frame_arrival_us = -1;
    int64_t next_capture_pts_us = -1;
    uint32_t last_paced_fps = 0;
    bool first_encoded_frame = true;

    void SetError(const std::string& msg) {
        std::lock_guard<std::mutex> lock(error_mutex);
        last_error = msg;
    }

    void ClearError() {
        std::lock_guard<std::mutex> lock(error_mutex);
        last_error.clear();
    }

    void SignalWake() {
        if (wake_event) {
            SetEvent(wake_event);
        }
    }

    void UpdateForegroundCaptureMode(CaptureMode mode) {
        ForegroundGameInfo updated;
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(fg_mutex);
            if (foreground_info.capture_mode != mode) {
                foreground_info.capture_mode = mode;
                updated = foreground_info;
                changed = true;
            }
        }
        if (changed && on_foreground_changed) {
            on_foreground_changed(updated);
        }
    }

    // --- Foreground Polling Thread ---
    void ForegroundPollLoop() {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

        while (!shutting_down.load(std::memory_order_acquire)) {
            PollForegroundOnce();

            std::unique_lock<std::mutex> lock(fg_poll_mutex);
            fg_poll_cv.wait_for(
                lock,
                std::chrono::milliseconds(kForegroundPollIntervalMs),
                [this]() { return shutting_down.load(std::memory_order_acquire); });
        }
    }

    void PollForegroundOnce() {
        ForegroundGameInfo current;
        {
            std::lock_guard<std::mutex> lock(fg_mutex);
            current = foreground_info;
        }

        ForegroundGameInfo next = current;

        // First validate whether any previously tracked game window closed
        if (current.connected && current.hwnd != 0) {
            HWND prev_hwnd = reinterpret_cast<HWND>(current.hwnd);
            if (!IsWindow(prev_hwnd)) {
                next.connected = false;
                next.process_id = 0;
                next.exe_name.clear();
                next.window_title.clear();
                next.hwnd = 0;
                next.is_elevated = false;
                if (!running.load(std::memory_order_acquire)) {
                    next.capture_mode = CaptureMode::Idle;
                }
            }
        }

        HWND fg = GetForegroundWindow();
        if (fg && IsWindow(fg) && IsWindowVisible(fg) && !IsIconic(fg)) {
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);

            if (pid != 0 && pid != self_pid) {
                const std::wstring cls = GetWindowClassWide(fg);
                if (!IsIgnoredWindowClass(cls) && IsCapturableWindowSize(fg)) {
                    std::wstring exe_w;
                    bool elevated = false;
                    if (QueryProcessDetails(pid, exe_w, elevated)) {
                        const std::wstring exe_lower = ToLowerWide(exe_w);
                        const bool ignored = !exe_lower.empty() && IsIgnoredExecutable(exe_lower);
                        if (!ignored) {
                            const std::wstring title_w = GetWindowTitleWide(fg);
                            next.connected = true;
                            next.process_id = static_cast<uint32_t>(pid);
                            next.exe_name = exe_w.empty()
                                ? (elevated ? "Elevated Game (Admin)" : "Unknown.exe")
                                : WideToUtf8(exe_w);
                            next.window_title = WideToUtf8(title_w);
                            next.hwnd = reinterpret_cast<uintptr_t>(fg);
                            next.is_elevated = elevated;
                        }
                    }
                }
            }
        }

        bool changed = false;
        bool target_hwnd_changed = false;
        {
            std::lock_guard<std::mutex> lock(fg_mutex);
            // Preserve capture_mode managed by capture worker while running
            next.capture_mode = foreground_info.capture_mode;
            if (!IsForegroundInfoEqual(foreground_info, next)) {
                target_hwnd_changed = (foreground_info.hwnd != next.hwnd) ||
                                      (foreground_info.connected != next.connected);
                foreground_info = next;
                changed = true;
            }
        }

        if (target_hwnd_changed) {
            target_changed.store(true, std::memory_order_release);
            SignalWake();
        }
        if (changed && on_foreground_changed) {
            on_foreground_changed(next);
        }
    }

    // --- D3D11 Device Initialization ---
    bool CreateDedicatedD3D11Device() {
        DestroyDedicatedD3D11Device();

        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> best_nvidia_adapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            UINT idx = 0;
            SIZE_T best_vram = 0;
            ComPtr<IDXGIAdapter1> adapter;
            while (factory->EnumAdapters1(idx++, &adapter) != DXGI_ERROR_NOT_FOUND) {
                DXGI_ADAPTER_DESC1 desc{};
                if (SUCCEEDED(adapter->GetDesc1(&desc))) {
                    if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0 &&
                        desc.VendorId == kNvidiaVendorId) {
                        if (!best_nvidia_adapter || desc.DedicatedVideoMemory > best_vram) {
                            best_nvidia_adapter = adapter;
                            best_vram = desc.DedicatedVideoMemory;
                        }
                    }
                }
                adapter.Reset();
            }
        }

        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        static constexpr D3D_FEATURE_LEVEL kLevels[] = {
            D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0,
        };
        D3D_FEATURE_LEVEL created_level = D3D_FEATURE_LEVEL_11_0;

        HRESULT hr = D3D11CreateDevice(
            best_nvidia_adapter.Get(),
            best_nvidia_adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            &d3d_device,
            &created_level,
            &d3d_context);

        if (FAILED(hr) && best_nvidia_adapter) {
            hr = D3D11CreateDevice(
                nullptr,
                D3D_DRIVER_TYPE_HARDWARE,
                nullptr,
                flags,
                kLevels,
                static_cast<UINT>(std::size(kLevels)),
                D3D11_SDK_VERSION,
                &d3d_device,
                &created_level,
                &d3d_context);
        }

        if (FAILED(hr) || !d3d_device || !d3d_context) {
            SetError("Failed to create dedicated Direct3D 11 video capture device.");
            return false;
        }

        ComPtr<ID3D10Multithread> multithread;
        if (SUCCEEDED(d3d_device.As(&multithread)) && multithread) {
            multithread->SetMultithreadProtected(TRUE);
        }

        hr = d3d_device.As(&video_device);
        if (FAILED(hr) || !video_device) {
            SetError("GPU does not expose ID3D11VideoDevice for hardware color conversion.");
            DestroyDedicatedD3D11Device();
            return false;
        }

        hr = d3d_context.As(&video_context);
        if (FAILED(hr) || !video_context) {
            SetError("GPU does not expose ID3D11VideoContext for hardware color conversion.");
            DestroyDedicatedD3D11Device();
            return false;
        }

        d3d_context.As(&video_context1); // Optional on older WDDM

        ComPtr<IDXGIDevice> dxgi_device;
        hr = d3d_device.As(&dxgi_device);
        if (FAILED(hr) || !dxgi_device) {
            SetError("Failed to query IDXGIDevice from capture D3D11 device.");
            DestroyDedicatedD3D11Device();
            return false;
        }

        ComPtr<IInspectable> inspectable;
        hr = CreateDirect3D11DeviceFromDXGIDevice(dxgi_device.Get(), &inspectable);
        if (FAILED(hr) || !inspectable) {
            SetError("Failed to bridge D3D11 device to Windows.Graphics.Capture.");
            DestroyDedicatedD3D11Device();
            return false;
        }

        hr = inspectable->QueryInterface(
            winrt::guid_of<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>(),
            winrt::put_abi(winrt_d3d_device));
        if (FAILED(hr) || !winrt_d3d_device) {
            SetError("Failed to obtain WinRT IDirect3DDevice interface.");
            DestroyDedicatedD3D11Device();
            return false;
        }

        return true;
    }

    void DestroyDedicatedD3D11Device() {
        DestroyVideoProcessor();
        winrt_d3d_device = nullptr;
        video_context1.Reset();
        video_context.Reset();
        video_device.Reset();
        d3d_context.Reset();
        d3d_device.Reset();
    }

    // --- Video Processor (Single-Pass GPU BGRA -> NV12 + Resize) ---
    void DestroyVideoProcessor() {
        video_processor.Reset();
        vp_enum.Reset();
        vp_src_w = 0;
        vp_src_h = 0;
        vp_dst_w = 0;
        vp_dst_h = 0;
    }

    bool EnsureVideoProcessor(uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, uint32_t fps) {
        if (video_processor && vp_enum &&
            vp_src_w == src_w && vp_src_h == src_h &&
            vp_dst_w == dst_w && vp_dst_h == dst_h) {
            return true;
        }

        DestroyVideoProcessor();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate.Numerator = fps > 0 ? fps : 60;
        desc.InputFrameRate.Denominator = 1;
        desc.InputWidth = src_w;
        desc.InputHeight = src_h;
        desc.OutputFrameRate.Numerator = fps > 0 ? fps : 60;
        desc.OutputFrameRate.Denominator = 1;
        desc.OutputWidth = dst_w;
        desc.OutputHeight = dst_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = video_device->CreateVideoProcessorEnumerator(&desc, &vp_enum);
        if (FAILED(hr) || !vp_enum) {
            SetError("Failed to create D3D11 video processor enumerator.");
            return false;
        }

        hr = video_device->CreateVideoProcessor(vp_enum.Get(), 0, &video_processor);
        if (FAILED(hr) || !video_processor) {
            DestroyVideoProcessor();
            SetError("Failed to create D3D11 video processor.");
            return false;
        }

        video_context->VideoProcessorSetStreamFrameFormat(
            video_processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        video_context->VideoProcessorSetStreamAutoProcessingMode(
            video_processor.Get(), 0, FALSE);

        // Configure BGRA sRGB/BT.709 full range -> NV12 BT.709 limited/studio range
        if (video_context1) {
            video_context1->VideoProcessorSetStreamColorSpace1(
                video_processor.Get(), 0, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
            video_context1->VideoProcessorSetOutputColorSpace1(
                video_processor.Get(), DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        } else {
            D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
            in_cs.Usage = 0;
            in_cs.RGB_Range = 0; // Full range RGB (0-255)
            in_cs.YCbCr_Matrix = 1; // BT.709
            in_cs.YCbCr_xvYCC = 0;
            in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            video_context->VideoProcessorSetStreamColorSpace(video_processor.Get(), 0, &in_cs);

            D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
            out_cs.Usage = 0;
            out_cs.RGB_Range = 0;
            out_cs.YCbCr_Matrix = 1; // BT.709
            out_cs.YCbCr_xvYCC = 0;
            out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            video_context->VideoProcessorSetOutputColorSpace(video_processor.Get(), &out_cs);
        }

        // Studio black background for aspect-ratio preserving letterboxing if needed
        D3D11_VIDEO_COLOR bg{};
        bg.YCbCr.Y = 16.0f / 255.0f;
        bg.YCbCr.Cb = 128.0f / 255.0f;
        bg.YCbCr.Cr = 128.0f / 255.0f;
        bg.YCbCr.A = 1.0f;
        video_context->VideoProcessorSetOutputBackgroundColor(video_processor.Get(), TRUE, &bg);

        RECT src_rect{0, 0, static_cast<LONG>(src_w), static_cast<LONG>(src_h)};
        RECT dst_rect{0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};

        // Preserve aspect ratio cleanly if source and output aspect ratios differ
        const double src_aspect = static_cast<double>(src_w) / static_cast<double>(src_h);
        const double dst_aspect = static_cast<double>(dst_w) / static_cast<double>(dst_h);
        if (std::abs(src_aspect - dst_aspect) > 0.01) {
            if (src_aspect > dst_aspect) {
                const uint32_t scaled_h = std::max<uint32_t>(
                    2, static_cast<uint32_t>(std::llround(static_cast<double>(dst_w) / src_aspect)) & ~1u);
                const LONG top = static_cast<LONG>((dst_h - scaled_h) / 2);
                dst_rect = {0, top, static_cast<LONG>(dst_w), top + static_cast<LONG>(scaled_h)};
            } else {
                const uint32_t scaled_w = std::max<uint32_t>(
                    2, static_cast<uint32_t>(std::llround(static_cast<double>(dst_h) * src_aspect)) & ~1u);
                const LONG left = static_cast<LONG>((dst_w - scaled_w) / 2);
                dst_rect = {left, 0, left + static_cast<LONG>(scaled_w), static_cast<LONG>(dst_h)};
            }
        }

        RECT target_rect{0, 0, static_cast<LONG>(dst_w), static_cast<LONG>(dst_h)};
        video_context->VideoProcessorSetStreamSourceRect(video_processor.Get(), 0, TRUE, &src_rect);
        video_context->VideoProcessorSetStreamDestRect(video_processor.Get(), 0, TRUE, &dst_rect);
        video_context->VideoProcessorSetOutputTargetRect(video_processor.Get(), TRUE, &target_rect);

        vp_src_w = src_w;
        vp_src_h = src_h;
        vp_dst_w = dst_w;
        vp_dst_h = dst_h;
        return true;
    }

    // --- Dynamic NVENC Loading & AV1 Verification ---
    bool LoadNvencLibrary() {
        if (nvenc_module) {
            return true;
        }

        nvenc_module = LoadLibraryA("nvEncodeAPI64.dll");
        if (!nvenc_module) {
            SetError("Could not load nvEncodeAPI64.dll. Make sure an NVIDIA GPU and driver 570+ are installed.");
            return false;
        }

        auto get_max_ver = reinterpret_cast<PFN_NvEncodeAPIGetMaxSupportedVersion>(
            GetProcAddress(nvenc_module, "NvEncodeAPIGetMaxSupportedVersion"));
        if (get_max_ver) {
            uint32_t max_ver = 0;
            if (get_max_ver(&max_ver) == NV_ENC_SUCCESS) {
                const uint32_t req_ver = (NVENCAPI_MAJOR_VERSION << 4) | NVENCAPI_MINOR_VERSION;
                if (max_ver < req_ver) {
                    FreeLibrary(nvenc_module);
                    nvenc_module = nullptr;
                    SetError("Installed NVIDIA driver is too old for NVENC API 13.0. Please update to driver 570 or newer.");
                    return false;
                }
            }
        }

        auto create_instance = reinterpret_cast<PFN_NvEncodeAPICreateInstance>(
            GetProcAddress(nvenc_module, "NvEncodeAPICreateInstance"));
        if (!create_instance) {
            FreeLibrary(nvenc_module);
            nvenc_module = nullptr;
            SetError("nvEncodeAPI64.dll is missing NvEncodeAPICreateInstance.");
            return false;
        }

        std::memset(&nvenc_fn, 0, sizeof(nvenc_fn));
        nvenc_fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        const NVENCSTATUS st = create_instance(&nvenc_fn);
        if (st != NV_ENC_SUCCESS) {
            FreeLibrary(nvenc_module);
            nvenc_module = nullptr;
            SetError("Failed to initialize NVENC API function list: " + NvencStatusToString(st));
            return false;
        }

        return true;
    }

    void UnloadNvencLibrary() {
        if (nvenc_module) {
            FreeLibrary(nvenc_module);
            nvenc_module = nullptr;
        }
        std::memset(&nvenc_fn, 0, sizeof(nvenc_fn));
    }

    bool VerifyAv1EncodeSupport() {
        if (!d3d_device || !nvenc_module) {
            return false;
        }

        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_params{};
        open_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open_params.device = d3d_device.Get();
        open_params.apiVersion = NVENCAPI_VERSION;

        void* probe_enc = nullptr;
        NVENCSTATUS st = nvenc_fn.nvEncOpenEncodeSessionEx(&open_params, &probe_enc);
        if (st != NV_ENC_SUCCESS || !probe_enc) {
            SetError("Could not open NVENC session on GPU: " + NvencStatusToString(st));
            return false;
        }

        bool av1_found = false;
        uint32_t guid_count = 0;
        if (nvenc_fn.nvEncGetEncodeGUIDCount(probe_enc, &guid_count) == NV_ENC_SUCCESS && guid_count > 0) {
            std::vector<GUID> guids(guid_count);
            uint32_t fetched = 0;
            if (nvenc_fn.nvEncGetEncodeGUIDs(probe_enc, guids.data(), guid_count, &fetched) == NV_ENC_SUCCESS) {
                for (uint32_t i = 0; i < fetched; ++i) {
                    if (std::memcmp(&guids[i], &NV_ENC_CODEC_AV1_GUID, sizeof(GUID)) == 0) {
                        av1_found = true;
                        break;
                    }
                }
            }
        }

        if (av1_found) {
            NV_ENC_CAPS_PARAM caps{};
            caps.version = NV_ENC_CAPS_PARAM_VER;
            caps.capsToQuery = NV_ENC_CAPS_NUM_MAX_BFRAMES;
            int max_b = 0;
            if (nvenc_fn.nvEncGetEncodeCaps(probe_enc, NV_ENC_CODEC_AV1_GUID, &caps, &max_b) == NV_ENC_SUCCESS) {
                max_supported_bframes = std::max(0, max_b);
            } else {
                max_supported_bframes = 0;
            }
        }

        nvenc_fn.nvEncDestroyEncoder(probe_enc);

        if (!av1_found) {
            SetError("Hardware AV1 encoding is not supported on this GPU. An NVIDIA RTX 40 or 50 series GPU is required.");
            return false;
        }
        return true;
    }

    // --- Surface Pool + NVENC AV1 Encoder Lifecycle ---
    void ReleaseSurfacePool() {
        for (auto& slot : surface_pool) {
            if (encoder && slot.mapped_resource) {
                nvenc_fn.nvEncUnmapInputResource(encoder, slot.mapped_resource);
                slot.mapped_resource = nullptr;
            }
            if (encoder && slot.registered_resource) {
                nvenc_fn.nvEncUnregisterResource(encoder, slot.registered_resource);
                slot.registered_resource = nullptr;
            }
            if (encoder && slot.bitstream_buffer) {
                nvenc_fn.nvEncDestroyBitstreamBuffer(encoder, slot.bitstream_buffer);
                slot.bitstream_buffer = nullptr;
            }
            slot.vp_output_view.Reset();
            slot.texture.Reset();
            slot.in_use = false;
            slot.encode_start_qpc = 0;
        }
        pending_slots.clear();
        pending_dts_pts.clear();
    }

    void FlushPendingBitstreams(bool emit_packets) {
        if (!encoder || !encoder_initialized || pending_slots.empty()) {
            return;
        }

        // Send EOS to flush any buffered B-frames cleanly
        NV_ENC_PIC_PARAMS eos_pic{};
        eos_pic.version = NV_ENC_PIC_PARAMS_VER;
        eos_pic.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        nvenc_fn.nvEncEncodePicture(encoder, &eos_pic);

        DrainPendingSlots(emit_packets);
    }

    void DestroyEncoder(bool flush_first) {
        if (encoder && encoder_initialized && flush_first) {
            FlushPendingBitstreams(false);
        }
        ReleaseSurfacePool();
        if (encoder) {
            nvenc_fn.nvEncDestroyEncoder(encoder);
            encoder = nullptr;
        }
        encoder_initialized = false;
        enc_width = 0;
        enc_height = 0;
        first_encoded_frame = true;
    }

    bool AllocateSurfacePool(uint32_t width, uint32_t height) {
        if (!encoder || !d3d_device || !video_device || !vp_enum) {
            return false;
        }

        D3D11_TEXTURE2D_DESC tex_desc{};
        tex_desc.Width = width;
        tex_desc.Height = height;
        tex_desc.MipLevels = 1;
        tex_desc.ArraySize = 1;
        tex_desc.Format = DXGI_FORMAT_NV12;
        tex_desc.SampleDesc.Count = 1;
        tex_desc.SampleDesc.Quality = 0;
        tex_desc.Usage = D3D11_USAGE_DEFAULT;
        tex_desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        tex_desc.CPUAccessFlags = 0;
        tex_desc.MiscFlags = 0;

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ov_desc{};
        ov_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ov_desc.Texture2D.MipSlice = 0;

        for (size_t i = 0; i < kSurfacePoolSize; ++i) {
            auto& slot = surface_pool[i];
            HRESULT hr = d3d_device->CreateTexture2D(&tex_desc, nullptr, &slot.texture);
            if (FAILED(hr) || !slot.texture) {
                SetError("Failed to pre-allocate NV12 GPU surface pool.");
                ReleaseSurfacePool();
                return false;
            }

            hr = video_device->CreateVideoProcessorOutputView(
                slot.texture.Get(), vp_enum.Get(), &ov_desc, &slot.vp_output_view);
            if (FAILED(hr) || !slot.vp_output_view) {
                SetError("Failed to create D3D11 video processor output view for NV12 surface.");
                ReleaseSurfacePool();
                return false;
            }

            NV_ENC_REGISTER_RESOURCE reg{};
            reg.version = NV_ENC_REGISTER_RESOURCE_VER;
            reg.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
            reg.width = width;
            reg.height = height;
            reg.pitch = 0;
            reg.subResourceIndex = 0;
            reg.resourceToRegister = slot.texture.Get();
            reg.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
            reg.bufferUsage = NV_ENC_INPUT_IMAGE;

            NVENCSTATUS st = nvenc_fn.nvEncRegisterResource(encoder, &reg);
            if (st != NV_ENC_SUCCESS) {
                SetError("Failed to register NV12 surface with NVENC: " + NvencStatusToString(st));
                ReleaseSurfacePool();
                return false;
            }
            slot.registered_resource = reg.registeredResource;

            NV_ENC_CREATE_BITSTREAM_BUFFER bs{};
            bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
            st = nvenc_fn.nvEncCreateBitstreamBuffer(encoder, &bs);
            if (st != NV_ENC_SUCCESS || !bs.bitstreamBuffer) {
                SetError("Failed to create NVENC output bitstream buffer: " + NvencStatusToString(st));
                ReleaseSurfacePool();
                return false;
            }
            slot.bitstream_buffer = bs.bitstreamBuffer;
            slot.in_use = false;
            slot.mapped_resource = nullptr;
            slot.encode_start_qpc = 0;
        }

        return true;
    }

    bool CreateEncoder(uint32_t width, uint32_t height, const AppConfig& cfg, NvencPreset preset) {
        DestroyEncoder(true);

        if (!d3d_device || !nvenc_module) {
            return false;
        }

        NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open_params{};
        open_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
        open_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
        open_params.device = d3d_device.Get();
        open_params.apiVersion = NVENCAPI_VERSION;

        NVENCSTATUS st = nvenc_fn.nvEncOpenEncodeSessionEx(&open_params, &encoder);
        if (st != NV_ENC_SUCCESS || !encoder) {
            SetError("Failed to open NVENC AV1 session: " + NvencStatusToString(st));
            return false;
        }

        // Verify AV1 codec GUID
        bool av1_supported = false;
        uint32_t guid_count = 0;
        if (nvenc_fn.nvEncGetEncodeGUIDCount(encoder, &guid_count) == NV_ENC_SUCCESS && guid_count > 0) {
            std::vector<GUID> guids(guid_count);
            uint32_t fetched = 0;
            if (nvenc_fn.nvEncGetEncodeGUIDs(encoder, guids.data(), guid_count, &fetched) == NV_ENC_SUCCESS) {
                for (uint32_t i = 0; i < fetched; ++i) {
                    if (std::memcmp(&guids[i], &NV_ENC_CODEC_AV1_GUID, sizeof(GUID)) == 0) {
                        av1_supported = true;
                        break;
                    }
                }
            }
        }
        if (!av1_supported) {
            SetError("NVENC AV1 codec GUID is not supported by this GPU/driver.");
            DestroyEncoder(false);
            return false;
        }

        // Query max B-frames cap
        NV_ENC_CAPS_PARAM caps{};
        caps.version = NV_ENC_CAPS_PARAM_VER;
        caps.capsToQuery = NV_ENC_CAPS_NUM_MAX_BFRAMES;
        int max_b = 0;
        if (nvenc_fn.nvEncGetEncodeCaps(encoder, NV_ENC_CODEC_AV1_GUID, &caps, &max_b) == NV_ENC_SUCCESS) {
            max_supported_bframes = std::max(0, max_b);
        }

        const uint32_t fps = static_cast<uint32_t>(std::clamp(cfg.fps, 15, 240));
        const uint32_t bitrate_kbps = static_cast<uint32_t>(std::clamp(cfg.bitrate_mbps, 2, 150)) * 1000u;
        const int clamped_bframes = std::clamp(cfg.b_frames, 0, std::min(2, max_supported_bframes));
        const GUID preset_guid = MapPresetToGuid(preset);

        NV_ENC_TUNING_INFO tuning =
            (clamped_bframes > 0 || static_cast<int>(preset) >= static_cast<int>(NvencPreset::P4))
                ? NV_ENC_TUNING_INFO_HIGH_QUALITY
                : NV_ENC_TUNING_INFO_LOW_LATENCY;

        auto configure_and_init = [&](NV_ENC_TUNING_INFO try_tuning) -> NVENCSTATUS {
            NV_ENC_PRESET_CONFIG preset_cfg{};
            preset_cfg.version = NV_ENC_PRESET_CONFIG_VER;
            preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;

            NVENCSTATUS ps = nvenc_fn.nvEncGetEncodePresetConfigEx(
                encoder, NV_ENC_CODEC_AV1_GUID, preset_guid, try_tuning, &preset_cfg);
            if (ps != NV_ENC_SUCCESS) {
                return ps;
            }

            enc_config = preset_cfg.presetCfg;
            enc_config.version = NV_ENC_CONFIG_VER;
            enc_config.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
            enc_config.gopLength = fps; // Forced 1-second GOP
            enc_config.frameIntervalP = 1 + clamped_bframes;

            enc_config.rcParams.rateControlMode = NV_ENC_PARAMS_RC_VBR;
            enc_config.rcParams.averageBitRate = bitrate_kbps * 1000u;
            enc_config.rcParams.maxBitRate = static_cast<uint32_t>(
                std::min<uint64_t>(UINT32_MAX, static_cast<uint64_t>(bitrate_kbps) * 1250ULL));
            enc_config.rcParams.vbvBufferSize = enc_config.rcParams.averageBitRate;
            enc_config.rcParams.vbvInitialDelay = enc_config.rcParams.vbvBufferSize;

            auto& av1 = enc_config.encodeCodecConfig.av1Config;
            av1.level = NV_ENC_LEVEL_AV1_AUTOSELECT;
            av1.tier = NV_ENC_TIER_AV1_0;
            av1.idrPeriod = fps; // Forced IDR every 1 second
            av1.chromaFormatIDC = 1; // 4:2:0
            av1.repeatSeqHdr = 1; // Repeat Sequence Header OBU on every keyframe
            av1.inputBitDepth = NV_ENC_BIT_DEPTH_8;
            av1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
            av1.colorPrimaries = NV_ENC_VUI_COLOR_PRIMARIES_BT709;
            av1.transferCharacteristics = NV_ENC_VUI_TRANSFER_CHARACTERISTIC_BT709;
            av1.matrixCoefficients = NV_ENC_VUI_MATRIX_COEFFS_BT709;
            av1.colorRange = 0; // BT.709 studio/limited range

            std::memset(&enc_init_params, 0, sizeof(enc_init_params));
            enc_init_params.version = NV_ENC_INITIALIZE_PARAMS_VER;
            enc_init_params.encodeGUID = NV_ENC_CODEC_AV1_GUID;
            enc_init_params.presetGUID = preset_guid;
            enc_init_params.tuningInfo = try_tuning;
            enc_init_params.encodeWidth = width;
            enc_init_params.encodeHeight = height;
            enc_init_params.darWidth = width;
            enc_init_params.darHeight = height;
            enc_init_params.frameRateNum = fps;
            enc_init_params.frameRateDen = 1;
            enc_init_params.enablePTD = 1;
            enc_init_params.enableEncodeAsync = 0;
            enc_init_params.maxEncodeWidth = width;
            enc_init_params.maxEncodeHeight = height;
            enc_init_params.encodeConfig = &enc_config;

            return nvenc_fn.nvEncInitializeEncoder(encoder, &enc_init_params);
        };

        st = configure_and_init(tuning);
        if (st != NV_ENC_SUCCESS && tuning != NV_ENC_TUNING_INFO_HIGH_QUALITY) {
            st = configure_and_init(NV_ENC_TUNING_INFO_HIGH_QUALITY);
        }
        if (st != NV_ENC_SUCCESS) {
            SetError("Failed to initialize NVENC AV1 encoder: " + NvencStatusToString(st));
            DestroyEncoder(false);
            return false;
        }

        encoder_initialized = true;
        enc_width = width;
        enc_height = height;
        enc_fps = fps;
        enc_bitrate_kbps = bitrate_kbps;
        enc_preset = preset;
        enc_bframes = clamped_bframes;
        first_encoded_frame = true;

        // Export AV1 Sequence Header bytes immediately after init
        std::vector<uint8_t> seq_header(1024, 0);
        uint32_t out_seq_size = 0;
        NV_ENC_SEQUENCE_PARAM_PAYLOAD seq_payload{};
        seq_payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
        seq_payload.inBufferSize = static_cast<uint32_t>(seq_header.size());
        seq_payload.spsppsBuffer = seq_header.data();
        seq_payload.outSPSPPSPayloadSize = &out_seq_size;

        if (nvenc_fn.nvEncGetSequenceParams(encoder, &seq_payload) == NV_ENC_SUCCESS &&
            out_seq_size > 0 && out_seq_size <= seq_header.size()) {
            seq_header.resize(out_seq_size);
        } else {
            seq_header.clear();
        }

        VideoStreamInfo info{};
        info.width = width;
        info.height = height;
        info.fps = fps;
        info.bitrate_kbps = bitrate_kbps;
        info.av1_sequence_header = std::move(seq_header);
        {
            std::lock_guard<std::mutex> lock(stream_mutex);
            stream_info = info;
        }
        if (on_stream_info) {
            on_stream_info(info);
        }

        if (!AllocateSurfacePool(width, height)) {
            DestroyEncoder(false);
            return false;
        }

        ClearError();
        return true;
    }

    bool TryReconfigureBitrateOnly(uint32_t new_bitrate_kbps) {
        if (!encoder || !encoder_initialized) {
            return false;
        }

        enc_config.rcParams.averageBitRate = new_bitrate_kbps * 1000u;
        enc_config.rcParams.maxBitRate = static_cast<uint32_t>(
            std::min<uint64_t>(UINT32_MAX, static_cast<uint64_t>(new_bitrate_kbps) * 1250ULL));
        enc_config.rcParams.vbvBufferSize = enc_config.rcParams.averageBitRate;
        enc_config.rcParams.vbvInitialDelay = enc_config.rcParams.vbvBufferSize;
        enc_init_params.encodeConfig = &enc_config;

        NV_ENC_RECONFIGURE_PARAMS reconf{};
        reconf.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        reconf.reInitEncodeParams = enc_init_params;
        reconf.resetEncoder = 1;
        reconf.forceIDR = 1;

        if (nvenc_fn.nvEncReconfigureEncoder(encoder, &reconf) == NV_ENC_SUCCESS) {
            enc_bitrate_kbps = new_bitrate_kbps;
            VideoStreamInfo info_copy;
            {
                std::lock_guard<std::mutex> lock(stream_mutex);
                stream_info.bitrate_kbps = new_bitrate_kbps;
                info_copy = stream_info;
            }
            if (on_stream_info) {
                on_stream_info(info_copy);
            }
            return true;
        }
        return false;
    }

    // --- WGC Session Management ---
    void ReleaseWgcSession() {
        if (capture_session) {
            try {
                capture_session.Close();
            } catch (...) {
            }
            capture_session = nullptr;
        }
        if (frame_pool) {
            if (has_frame_arrived_token) {
                try {
                    frame_pool.FrameArrived(frame_arrived_token);
                } catch (...) {
                }
                has_frame_arrived_token = false;
            }
            try {
                frame_pool.Close();
            } catch (...) {
            }
            frame_pool = nullptr;
        }
        if (capture_item) {
            if (has_item_closed_token) {
                try {
                    capture_item.Closed(item_closed_token);
                } catch (...) {
                }
                has_item_closed_token = false;
            }
            capture_item = nullptr;
        }
        pool_size = {0, 0};
        capture_item_closed.store(false, std::memory_order_release);
        session_received_any_frame = false;
        active_capture_mode = CaptureMode::Idle;
        next_capture_pts_us = -1;
        last_paced_fps = 0;
    }

    bool ApplyCursorSetting() {
        if (!capture_session) {
            return false;
        }
        bool capture_cursor = false;
        {
            std::lock_guard<std::mutex> lock(config_mutex);
            capture_cursor = config.capture_cursor;
        }
        if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
            try {
                capture_session.IsCursorCaptureEnabled(capture_cursor);
                return true;
            } catch (...) {
            }
        }
        return false;
    }

    bool StartWgcSession(bool force_monitor) {
        ReleaseWgcSession();

        if (!winrt_d3d_device) {
            return false;
        }

        bool allow_desktop = false;
        {
            std::lock_guard<std::mutex> lock(config_mutex);
            allow_desktop = config.allow_desktop_capture;
        }

        ForegroundGameInfo fg;
        {
            std::lock_guard<std::mutex> lock(fg_mutex);
            fg = foreground_info;
        }

        HWND desired_hwnd = (fg.connected && fg.hwnd != 0) ? reinterpret_cast<HWND>(fg.hwnd) : nullptr;
        if (desired_hwnd && !IsWindow(desired_hwnd)) {
            desired_hwnd = nullptr;
        }

        if (!allow_desktop && (desired_hwnd == nullptr || force_monitor)) {
            active_hwnd = nullptr;
            active_capture_mode = CaptureMode::Idle;
            UpdateForegroundCaptureMode(CaptureMode::Idle);
            return false;
        }

        bool use_monitor = allow_desktop &&
                           (force_monitor || (desired_hwnd == nullptr) || (desired_hwnd == fallback_hwnd));

        winrt::com_ptr<IGraphicsCaptureItemInterop> interop;
        try {
            interop = winrt::get_activation_factory<
                winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
                IGraphicsCaptureItemInterop>();
        } catch (...) {
            SetError("Windows.Graphics.Capture is unavailable on this version of Windows.");
            return false;
        }

        if (!interop) {
            SetError("Could not obtain IGraphicsCaptureItemInterop.");
            return false;
        }

        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{nullptr};
        CaptureMode chosen_mode = CaptureMode::Idle;

        if (!use_monitor && desired_hwnd) {
            HRESULT hr = interop->CreateForWindow(
                desired_hwnd,
                winrt::guid_of<winrt::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item));
            if (SUCCEEDED(hr) && item) {
                chosen_mode = CaptureMode::WindowCapture;
                active_hwnd = desired_hwnd;
            } else {
                if (!allow_desktop) {
                    active_hwnd = nullptr;
                    active_capture_mode = CaptureMode::Idle;
                    UpdateForegroundCaptureMode(CaptureMode::Idle);
                    return false;
                }
                use_monitor = true;
            }
        }

        if (use_monitor) {
            if (!allow_desktop) {
                active_hwnd = nullptr;
                active_capture_mode = CaptureMode::Idle;
                UpdateForegroundCaptureMode(CaptureMode::Idle);
                return false;
            }
            HMONITOR hmon = nullptr;
            if (desired_hwnd && IsWindow(desired_hwnd)) {
                hmon = MonitorFromWindow(desired_hwnd, MONITOR_DEFAULTTOPRIMARY);
            }
            if (!hmon) {
                hmon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
            }
            HRESULT hr = interop->CreateForMonitor(
                hmon,
                winrt::guid_of<winrt::Windows::Graphics::Capture::IGraphicsCaptureItem>(),
                winrt::put_abi(item));
            if (FAILED(hr) || !item) {
                SetError("Failed to start primary monitor capture via Windows.Graphics.Capture.");
                return false;
            }
            chosen_mode = CaptureMode::MonitorFallback;
            active_hwnd = desired_hwnd;
        }

        try {
            const auto size = item.Size();
            if (size.Width <= 0 || size.Height <= 0) {
                return false;
            }

            capture_item = item;
            item_closed_token = capture_item.Closed([this](auto&&, auto&&) {
                capture_item_closed.store(true, std::memory_order_release);
                SignalWake();
            });
            has_item_closed_token = true;

            frame_pool = winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrt_d3d_device,
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                4,
                size);
            pool_size = size;

            frame_arrived_token = frame_pool.FrameArrived([this](auto&&, auto&&) {
                if (frame_arrived_event) {
                    SetEvent(frame_arrived_event);
                }
            });
            has_frame_arrived_token = true;

            capture_session = frame_pool.CreateCaptureSession(capture_item);

            // Guard Windows 10/11 optional properties so older Windows 10 builds never crash
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsBorderRequired")) {
                try {
                    capture_session.IsBorderRequired(false);
                } catch (...) {
                }
            }

            // Unthrottle Windows 11 WGC capture cadence for high-FPS (120/144/180/240 FPS)
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession", L"MinUpdateInterval")) {
                try {
                    capture_session.MinUpdateInterval(winrt::Windows::Foundation::TimeSpan{0});
                } catch (...) {
                }
            }

            ApplyCursorSetting();

            capture_session.StartCapture();
        } catch (...) {
            ReleaseWgcSession();
            SetError("Exception while starting Windows.Graphics.Capture session.");
            return false;
        }

        active_capture_mode = chosen_mode;
        session_start_us = MasterClock::Instance().NowUs();
        session_received_any_frame = false;
        UpdateForegroundCaptureMode(chosen_mode);
        return true;
    }

    // --- Drain Encoded Bitstreams from Pending Slots ---
    void DrainPendingSlots(bool emit_packets) {
        const int64_t frame_duration_us = 1'000'000LL / std::max<uint32_t>(1u, enc_fps);
        const int64_t bframe_offset_us = static_cast<int64_t>(enc_bframes) * frame_duration_us;
        const double qpc_freq = static_cast<double>(MasterClock::Instance().Frequency());
        const double frame_budget_ms = 1000.0 / static_cast<double>(std::max<uint32_t>(1u, enc_fps));

        while (!pending_slots.empty()) {
            const size_t slot_idx = pending_slots.front();
            pending_slots.pop_front();
            auto& slot = surface_pool[slot_idx];

            int64_t submit_ts_us = 0;
            if (!pending_dts_pts.empty()) {
                submit_ts_us = pending_dts_pts.front();
                pending_dts_pts.pop_front();
            }

            if (emit_packets && encoder && slot.bitstream_buffer) {
                NV_ENC_LOCK_BITSTREAM lock_bs{};
                lock_bs.version = NV_ENC_LOCK_BITSTREAM_VER;
                lock_bs.outputBitstream = slot.bitstream_buffer;
                lock_bs.doNotWait = 0;

                const NVENCSTATUS st = nvenc_fn.nvEncLockBitstream(encoder, &lock_bs);
                if (st == NV_ENC_SUCCESS) {
                    const int64_t end_qpc = MasterClock::Instance().RawQpc();
                    const double encode_ms = (slot.encode_start_qpc > 0)
                        ? (static_cast<double>(end_qpc - slot.encode_start_qpc) * 1000.0 / qpc_freq)
                        : 0.0;

                    if (lock_bs.bitstreamBufferPtr && lock_bs.bitstreamSizeInBytes > 0) {
                        const bool is_key =
                            (lock_bs.pictureType == NV_ENC_PIC_TYPE_IDR) ||
                            (lock_bs.pictureType == NV_ENC_PIC_TYPE_I);

                        if (is_key || gop_id == 0) {
                            ++gop_id;
                        }

                        const int64_t pts_us = static_cast<int64_t>(lock_bs.outputTimeStamp);
                        int64_t dts_us = (enc_bframes > 0) ? (submit_ts_us - bframe_offset_us) : pts_us;
                        if (dts_us > pts_us) {
                            dts_us = pts_us;
                        }
                        if (last_output_dts_us >= 0 && dts_us <= last_output_dts_us) {
                            dts_us = last_output_dts_us + 1;
                        }
                        last_output_dts_us = dts_us;

                        EncodedPacket pkt{};
                        pkt.kind = PacketKind::VideoAV1;
                        pkt.pts_us = pts_us;
                        pkt.dts_us = dts_us;
                        pkt.duration_us = frame_duration_us;
                        pkt.is_keyframe = is_key;
                        pkt.gop_id = gop_id;
                        pkt.sequence_index = sequence_index++;

                        const auto* raw = static_cast<const uint8_t*>(lock_bs.bitstreamBufferPtr);
                        pkt.data.assign(raw, raw + lock_bs.bitstreamSizeInBytes);

                        // Update telemetry
                        const int64_t now_us = MasterClock::Instance().NowUs();
                        {
                            std::lock_guard<std::mutex> lock(telemetry_mutex);
                            telemetry.total_frames_captured++;
                            if (telemetry.total_frames_captured == 1) {
                                telemetry.avg_encode_latency_ms = encode_ms;
                                telemetry.max_encode_latency_ms = encode_ms;
                            } else {
                                telemetry.avg_encode_latency_ms =
                                    telemetry.avg_encode_latency_ms * 0.85 + encode_ms * 0.15;
                                // Gentle peak decay so old transient spikes recover cleanly
                                telemetry.max_encode_latency_ms =
                                    std::max(encode_ms, telemetry.max_encode_latency_ms * 0.995);
                            }
                            if (encode_ms > frame_budget_ms) {
                                telemetry.late_capture_frames++;
                            }

                            fps_window_us.push_back(now_us);
                            while (!fps_window_us.empty() && (now_us - fps_window_us.front()) > 1'000'000LL) {
                                fps_window_us.pop_front();
                            }
                            telemetry.current_fps = static_cast<double>(fps_window_us.size());
                            telemetry.is_capturing = true;
                        }

                        nvenc_fn.nvEncUnlockBitstream(encoder, slot.bitstream_buffer);

                        if (on_packet) {
                            on_packet(std::move(pkt));
                        }
                    } else {
                        nvenc_fn.nvEncUnlockBitstream(encoder, slot.bitstream_buffer);
                    }
                } else {
                    std::lock_guard<std::mutex> lock(telemetry_mutex);
                    telemetry.dropped_frames++;
                }
            }

            if (encoder && slot.mapped_resource) {
                nvenc_fn.nvEncUnmapInputResource(encoder, slot.mapped_resource);
                slot.mapped_resource = nullptr;
            }
            slot.in_use = false;
            slot.encode_start_qpc = 0;
        }
    }

    size_t AcquireFreeSurfaceSlot() {
        for (size_t i = 0; i < kSurfacePoolSize; ++i) {
            if (!surface_pool[i].in_use) {
                return i;
            }
        }
        return kSurfacePoolSize;
    }

    // --- Process Single WGC Frame (GPU Convert + Zero-Copy NVENC AV1) ---
    bool ProcessCapturedFrame(
        const winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame& frame,
        bool& out_device_lost) {
        out_device_lost = false;

        const auto content_size = frame.ContentSize();
        if (content_size.Width <= 0 || content_size.Height <= 0) {
            return true;
        }

        // Handle window / monitor resize cleanly without crashing
        if (content_size.Width != pool_size.Width || content_size.Height != pool_size.Height) {
            try {
                frame_pool.Recreate(
                    winrt_d3d_device,
                    winrt::Windows::Graphics::DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized,
                    4,
                    content_size);
                pool_size = content_size;
            } catch (...) {
                out_device_lost = IsDeviceLostHr(d3d_device ? d3d_device->GetDeviceRemovedReason() : S_OK);
                return false;
            }
        }

        session_received_any_frame = true;

        // Grab latest config snapshot
        AppConfig cfg_copy;
        NvencPreset preset_copy;
        {
            std::lock_guard<std::mutex> lock(config_mutex);
            cfg_copy = config;
            preset_copy = active_preset;
        }

        const int64_t now_us = MasterClock::Instance().NowUs();
        const uint32_t target_fps = static_cast<uint32_t>(std::clamp(cfg_copy.fps, 15, 240));
        const int64_t target_interval_us = 1'000'000LL / target_fps;

        // Fractional-frame accumulator pacer for smooth 30-240 FPS capture
        if (target_fps != last_paced_fps) {
            next_capture_pts_us = -1;
            last_paced_fps = target_fps;
        }
        if (next_capture_pts_us < 0 || (now_us - next_capture_pts_us) > (target_interval_us * 3)) {
            next_capture_pts_us = now_us;
        }
        if (now_us < next_capture_pts_us - (target_interval_us / 4)) {
            return true;
        }
        next_capture_pts_us += target_interval_us;
        if (now_us > next_capture_pts_us + target_interval_us) {
            next_capture_pts_us = now_us + target_interval_us;
        }

        // Track late capture intervals (ignoring long Alt-Tab / static desktop pauses > 500ms)
        if (last_frame_arrival_us >= 0) {
            const int64_t arrival_gap_us = now_us - last_frame_arrival_us;
            if (arrival_gap_us > (target_interval_us * 2) && arrival_gap_us < 500'000LL) {
                std::lock_guard<std::mutex> lock(telemetry_mutex);
                telemetry.late_capture_frames++;
            }
        }
        last_frame_arrival_us = now_us;

        // Extract ID3D11Texture2D from WGC frame surface
        ComPtr<ID3D11Texture2D> src_tex;
        {
            auto surface = frame.Surface();
            if (!surface) {
                return true;
            }
            ComPtr<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
            auto* unk = static_cast<IUnknown*>(winrt::get_abi(surface));
            if (!unk || FAILED(unk->QueryInterface(IID_PPV_ARGS(&access))) || !access) {
                return true;
            }
            const HRESULT hr = access->GetInterface(IID_PPV_ARGS(&src_tex));
            if (FAILED(hr) || !src_tex) {
                if (IsDeviceLostHr(hr) || IsDeviceLostHr(d3d_device->GetDeviceRemovedReason())) {
                    out_device_lost = true;
                }
                return false;
            }
        }

        D3D11_TEXTURE2D_DESC src_desc{};
        src_tex->GetDesc(&src_desc);
        const uint32_t src_w = std::min<uint32_t>(
            src_desc.Width, static_cast<uint32_t>(content_size.Width));
        const uint32_t src_h = std::min<uint32_t>(
            src_desc.Height, static_cast<uint32_t>(content_size.Height));
        if (src_w < 2 || src_h < 2) {
            return true;
        }

        uint32_t dst_w = 0;
        uint32_t dst_h = 0;
        ResolveTargetDimensions(cfg_copy.resolution, src_w, src_h, dst_w, dst_h);

        const uint32_t desired_bitrate_kbps =
            static_cast<uint32_t>(std::clamp(cfg_copy.bitrate_mbps, 2, 150)) * 1000u;
        const int desired_bframes = std::clamp(cfg_copy.b_frames, 0, std::min(2, max_supported_bframes));

        const bool vp_changed =
            (!video_processor || vp_src_w != src_w || vp_src_h != src_h ||
             vp_dst_w != dst_w || vp_dst_h != dst_h);
        const bool need_encoder_recreate =
            (!encoder_initialized ||
             enc_width != dst_w || enc_height != dst_h ||
             enc_fps != target_fps ||
             enc_preset != preset_copy ||
             enc_bframes != desired_bframes);
        const bool need_bitrate_update =
            (!need_encoder_recreate && enc_bitrate_kbps != desired_bitrate_kbps);

        if (vp_changed) {
            // VideoProcessorOutputViews depend on vp_enum; recreate encoder pool if vp_enum changes
            if (!need_encoder_recreate && encoder_initialized) {
                DestroyEncoder(true);
            }
            if (!EnsureVideoProcessor(src_w, src_h, dst_w, dst_h, target_fps)) {
                out_device_lost = IsDeviceLostHr(d3d_device->GetDeviceRemovedReason());
                return false;
            }
        }

        if (!encoder_initialized || need_encoder_recreate) {
            if (!CreateEncoder(dst_w, dst_h, cfg_copy, preset_copy)) {
                out_device_lost = IsDeviceLostHr(d3d_device->GetDeviceRemovedReason());
                return false;
            }
        } else if (need_bitrate_update) {
            if (!TryReconfigureBitrateOnly(desired_bitrate_kbps)) {
                if (!CreateEncoder(dst_w, dst_h, cfg_copy, preset_copy)) {
                    out_device_lost = IsDeviceLostHr(d3d_device->GetDeviceRemovedReason());
                    return false;
                }
            }
        }

        // Acquire a pre-allocated NV12 GPU surface from the fixed 8-slot pool
        const size_t slot_idx = AcquireFreeSurfaceSlot();
        if (slot_idx >= kSurfacePoolSize) {
            std::lock_guard<std::mutex> lock(telemetry_mutex);
            telemetry.dropped_frames++;
            return true;
        }

        auto& slot = surface_pool[slot_idx];
        slot.in_use = true;
        slot.encode_start_qpc = MasterClock::Instance().RawQpc();

        // Single-pass GPU BGRA -> NV12 color conversion + resize
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC iv_desc{};
        iv_desc.FourCC = 0;
        iv_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        iv_desc.Texture2D.MipSlice = 0;
        iv_desc.Texture2D.ArraySlice = 0;

        ComPtr<ID3D11VideoProcessorInputView> input_view;
        HRESULT hr = video_device->CreateVideoProcessorInputView(
            src_tex.Get(), vp_enum.Get(), &iv_desc, &input_view);
        if (FAILED(hr) || !input_view) {
            slot.in_use = false;
            if (IsDeviceLostHr(hr) || IsDeviceLostHr(d3d_device->GetDeviceRemovedReason())) {
                out_device_lost = true;
            }
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM vp_stream{};
        vp_stream.Enable = TRUE;
        vp_stream.OutputIndex = 0;
        vp_stream.InputFrameOrField = 0;
        vp_stream.pInputSurface = input_view.Get();

        hr = video_context->VideoProcessorBlt(
            video_processor.Get(), slot.vp_output_view.Get(), 0, 1, &vp_stream);
        input_view.Reset();

        if (FAILED(hr)) {
            slot.in_use = false;
            if (IsDeviceLostHr(hr) || IsDeviceLostHr(d3d_device->GetDeviceRemovedReason())) {
                out_device_lost = true;
            }
            return false;
        }

        // Map registered NV12 surface directly into NVENC (zero-copy)
        NV_ENC_MAP_INPUT_RESOURCE map_params{};
        map_params.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
        map_params.registeredResource = slot.registered_resource;

        NVENCSTATUS st = nvenc_fn.nvEncMapInputResource(encoder, &map_params);
        if (st != NV_ENC_SUCCESS) {
            slot.in_use = false;
            if (st == NV_ENC_ERR_DEVICE_NOT_EXIST || IsDeviceLostHr(d3d_device->GetDeviceRemovedReason())) {
                out_device_lost = true;
            }
            std::lock_guard<std::mutex> lock(telemetry_mutex);
            telemetry.dropped_frames++;
            return false;
        }
        slot.mapped_resource = map_params.mappedResource;

        // Monotonic MasterClock microsecond timestamp (shared epoch with WASAPI audio)
        int64_t pts_us = now_us;
        if (last_input_pts_us >= 0 && pts_us <= last_input_pts_us) {
            pts_us = last_input_pts_us + 1;
        }
        last_input_pts_us = pts_us;

        NV_ENC_PIC_PARAMS pic{};
        pic.version = NV_ENC_PIC_PARAMS_VER;
        pic.inputWidth = enc_width;
        pic.inputHeight = enc_height;
        pic.inputPitch = enc_width;
        pic.inputBuffer = slot.mapped_resource;
        pic.outputBitstream = slot.bitstream_buffer;
        pic.bufferFmt = NV_ENC_BUFFER_FORMAT_NV12;
        pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
        pic.inputTimeStamp = static_cast<uint64_t>(pts_us);
        pic.inputDuration = static_cast<uint64_t>(target_interval_us);
        pic.frameIdx = frame_idx++;

        if (force_idr.exchange(false, std::memory_order_acq_rel) || first_encoded_frame) {
            pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR;
            first_encoded_frame = false;
        }

        pending_slots.push_back(slot_idx);
        pending_dts_pts.push_back(pts_us);

        st = nvenc_fn.nvEncEncodePicture(encoder, &pic);
        if (st == NV_ENC_SUCCESS) {
            DrainPendingSlots(true);
            return true;
        }
        if (st == NV_ENC_ERR_NEED_MORE_INPUT) {
            // Normal when B-frames > 0; slot remains queued until NVENC outputs it
            return true;
        }

        // Encode failure: unwind slot cleanly
        pending_slots.pop_back();
        pending_dts_pts.pop_back();
        if (slot.mapped_resource) {
            nvenc_fn.nvEncUnmapInputResource(encoder, slot.mapped_resource);
            slot.mapped_resource = nullptr;
        }
        slot.in_use = false;

        {
            std::lock_guard<std::mutex> lock(telemetry_mutex);
            telemetry.dropped_frames++;
        }

        if (st == NV_ENC_ERR_DEVICE_NOT_EXIST || IsDeviceLostHr(d3d_device->GetDeviceRemovedReason())) {
            out_device_lost = true;
        } else {
            SetError("NVENC encode error: " + NvencStatusToString(st));
        }
        return false;
    }

    // --- Full Device Lost Recovery ---
    bool RecoverFromDeviceLost() {
        ReleaseWgcSession();
        DestroyEncoder(false);
        DestroyDedicatedD3D11Device();

        // Wait briefly before recreating GPU resources (interruptible)
        if (wake_event) {
            WaitForSingleObject(wake_event, 250);
        }
        if (stop_capture_requested.load(std::memory_order_acquire)) {
            return false;
        }

        if (!CreateDedicatedD3D11Device()) {
            return false;
        }
        if (!VerifyAv1EncodeSupport()) {
            return false;
        }
        fallback_hwnd = nullptr;
        return StartWgcSession(false);
    }

    // --- Capture + Encode MTA Worker Thread ---
    void CaptureWorkerMain(std::promise<bool> startup_promise) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        WinRtApartmentGuard winrt_guard;

        bool startup_ok = false;
        if (CreateDedicatedD3D11Device() && LoadNvencLibrary() && VerifyAv1EncodeSupport()) {
            startup_ok = true;
        }

        if (!startup_ok) {
            DestroyDedicatedD3D11Device();
            UnloadNvencLibrary();
            running.store(false, std::memory_order_release);
            startup_promise.set_value(false);
            return;
        }

        running.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(telemetry_mutex);
            telemetry.is_capturing = true;
        }
        startup_promise.set_value(true);

        auto is_desktop_allowed = [this]() -> bool {
            std::lock_guard<std::mutex> lock(config_mutex);
            return config.allow_desktop_capture;
        };

        auto has_connected_game = [this]() -> bool {
            std::lock_guard<std::mutex> lock(fg_mutex);
            return foreground_info.connected &&
                   foreground_info.hwnd != 0 &&
                   IsWindow(reinterpret_cast<HWND>(foreground_info.hwnd));
        };

        // Start initial WGC session (foreground game if present, or monitor only if desktop capture is opted in)
        if (is_desktop_allowed() || has_connected_game()) {
            StartWgcSession(false);
        } else {
            active_capture_mode = CaptureMode::Idle;
            UpdateForegroundCaptureMode(CaptureMode::Idle);
        }

        HANDLE wait_handles[2] = { frame_arrived_event, wake_event };

        while (!stop_capture_requested.load(std::memory_order_acquire)) {
            // Handle config / cursor updates
            if (cursor_update_requested.exchange(false, std::memory_order_acq_rel)) {
                ApplyCursorSetting();
            }

            if (desktop_policy_changed.exchange(false, std::memory_order_acq_rel)) {
                const bool allow_desktop = is_desktop_allowed();
                if (!allow_desktop && active_capture_mode == CaptureMode::MonitorFallback) {
                    ReleaseWgcSession();
                    DestroyEncoder(true);
                    fallback_hwnd = nullptr;
                    active_hwnd = nullptr;
                    active_capture_mode = CaptureMode::Idle;
                    UpdateForegroundCaptureMode(CaptureMode::Idle);
                    if (has_connected_game()) {
                        StartWgcSession(false);
                    }
                } else if (allow_desktop && !capture_session) {
                    StartWgcSession(false);
                }
            }

            if (reconfigure_requested.exchange(false, std::memory_order_acq_rel)) {
                // Encoder reconfigure happens automatically on the next frame based on latest config/preset;
                // force IDR so any bitrate/preset transition starts cleanly on a keyframe.
                force_idr.store(true, std::memory_order_release);
            }

            // Handle closed game window (game exited)
            if (capture_item_closed.exchange(false, std::memory_order_acq_rel)) {
                ReleaseWgcSession();
                DestroyEncoder(true);
                fallback_hwnd = nullptr;
                active_hwnd = nullptr;
                UpdateForegroundCaptureMode(CaptureMode::Idle);
                if (is_desktop_allowed() || has_connected_game()) {
                    StartWgcSession(false);
                }
            }

            // Handle foreground game switch
            if (target_changed.exchange(false, std::memory_order_acq_rel)) {
                ForegroundGameInfo fg;
                {
                    std::lock_guard<std::mutex> lock(fg_mutex);
                    fg = foreground_info;
                }
                HWND new_hwnd = (fg.connected && fg.hwnd != 0) ? reinterpret_cast<HWND>(fg.hwnd) : nullptr;
                if (new_hwnd != active_hwnd) {
                    fallback_hwnd = nullptr;
                    if (new_hwnd == nullptr && !is_desktop_allowed()) {
                        ReleaseWgcSession();
                        DestroyEncoder(true);
                        active_hwnd = nullptr;
                        UpdateForegroundCaptureMode(CaptureMode::Idle);
                    } else {
                        StartWgcSession(false);
                    }
                }
            }

            // Handle zero-frame Exclusive Fullscreen fallback after ~2 seconds (only when desktop capture is allowed)
            if (capture_session &&
                active_capture_mode == CaptureMode::WindowCapture &&
                !session_received_any_frame) {
                if (is_desktop_allowed()) {
                    const int64_t elapsed_us = MasterClock::Instance().NowUs() - session_start_us;
                    if (elapsed_us >= kZeroFrameFallbackUs) {
                        fallback_hwnd = active_hwnd;
                        StartWgcSession(true);
                    }
                }
            }

            // If we don't have an active WGC session yet, retry only when desktop capture is opted in or a game is connected
            if (!capture_session && (is_desktop_allowed() || has_connected_game())) {
                StartWgcSession(false);
            }

            const DWORD wait_res = WaitForMultipleObjects(2, wait_handles, FALSE, 50);
            if (stop_capture_requested.load(std::memory_order_acquire)) {
                break;
            }

            if (wait_res == WAIT_OBJECT_0 && frame_pool) {
                // Collect up to 2 newest queued frames per wake so high-FPS bursts aren't halved
                std::vector<winrt::Windows::Graphics::Capture::Direct3D11CaptureFrame> queued_frames;
                queued_frames.reserve(4);
                uint64_t skipped_stale = 0;
                try {
                    while (auto next = frame_pool.TryGetNextFrame()) {
                        if (queued_frames.size() >= 2) {
                            queued_frames.front().Close();
                            queued_frames.erase(queued_frames.begin());
                            ++skipped_stale;
                        }
                        queued_frames.push_back(std::move(next));
                    }
                } catch (...) {
                    for (auto& f : queued_frames) {
                        try {
                            f.Close();
                        } catch (...) {
                        }
                    }
                    queued_frames.clear();
                    if (IsDeviceLostHr(d3d_device ? d3d_device->GetDeviceRemovedReason() : S_OK)) {
                        RecoverFromDeviceLost();
                        continue;
                    }
                }

                if (skipped_stale > 0) {
                    std::lock_guard<std::mutex> lock(telemetry_mutex);
                    telemetry.dropped_frames += skipped_stale;
                }

                for (size_t i = 0; i < queued_frames.size(); ++i) {
                    bool device_lost = false;
                    const bool ok = ProcessCapturedFrame(queued_frames[i], device_lost);
                    try {
                        queued_frames[i].Close();
                    } catch (...) {
                    }
                    if (!ok && device_lost) {
                        for (size_t j = i + 1; j < queued_frames.size(); ++j) {
                            try {
                                queued_frames[j].Close();
                            } catch (...) {
                            }
                        }
                        RecoverFromDeviceLost();
                        break;
                    }
                }
            }
        }

        // Clean teardown in reverse dependency order
        ReleaseWgcSession();
        DestroyEncoder(true);
        DestroyDedicatedD3D11Device();
        UnloadNvencLibrary();

        fallback_hwnd = nullptr;
        active_hwnd = nullptr;
        active_capture_mode = CaptureMode::Idle;
        UpdateForegroundCaptureMode(CaptureMode::Idle);

        {
            std::lock_guard<std::mutex> lock(telemetry_mutex);
            telemetry.is_capturing = false;
            telemetry.current_fps = 0.0;
            fps_window_us.clear();
        }
        running.store(false, std::memory_order_release);
    }
};

// --- CaptureNvencPipeline Public Interface ---

CaptureNvencPipeline::CaptureNvencPipeline()
    : impl_(std::make_unique<Impl>()) {}

CaptureNvencPipeline::~CaptureNvencPipeline() {
    Shutdown();
}

bool CaptureNvencPipeline::Initialize(
    const AppConfig& config,
    PacketCallback on_packet,
    StreamInfoCallback on_stream_info,
    ForegroundCallback on_foreground_changed) {
    if (impl_->initialized.load(std::memory_order_acquire)) {
        Shutdown();
    }

    impl_->shutting_down.store(false, std::memory_order_release);
    impl_->stop_capture_requested.store(false, std::memory_order_release);
    impl_->self_pid = GetCurrentProcessId();

    {
        std::lock_guard<std::mutex> lock(impl_->config_mutex);
        impl_->config = config;
        impl_->active_preset = config.nvenc_preset;
    }

    impl_->on_packet = std::move(on_packet);
    impl_->on_stream_info = std::move(on_stream_info);
    impl_->on_foreground_changed = std::move(on_foreground_changed);

    impl_->wake_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    impl_->frame_arrived_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl_->wake_event || !impl_->frame_arrived_event) {
        impl_->SetError("Failed to create capture synchronization events.");
        Shutdown();
        return false;
    }

    impl_->initialized.store(true, std::memory_order_release);

    // Start low-priority 1.5s foreground game detection thread
    impl_->fg_poll_thread = std::thread([this]() {
        impl_->ForegroundPollLoop();
    });

    return true;
}

bool CaptureNvencPipeline::Start() {
    if (!impl_->initialized.load(std::memory_order_acquire)) {
        impl_->SetError("Capture pipeline must be initialized before starting.");
        return false;
    }
    if (impl_->running.load(std::memory_order_acquire)) {
        return true;
    }

    if (impl_->capture_thread.joinable()) {
        impl_->capture_thread.join();
    }

    impl_->stop_capture_requested.store(false, std::memory_order_release);
    impl_->force_idr.store(true, std::memory_order_release);
    impl_->reconfigure_requested.store(false, std::memory_order_release);
    impl_->cursor_update_requested.store(false, std::memory_order_release);
    impl_->desktop_policy_changed.store(false, std::memory_order_release);
    impl_->target_changed.store(false, std::memory_order_release);
    impl_->capture_item_closed.store(false, std::memory_order_release);
    impl_->next_capture_pts_us = -1;
    impl_->last_paced_fps = 0;
    impl_->ClearError();

    ResetEvent(impl_->wake_event);
    ResetEvent(impl_->frame_arrived_event);

    std::promise<bool> startup_promise;
    std::future<bool> startup_future = startup_promise.get_future();

    impl_->capture_thread = std::thread([this, p = std::move(startup_promise)]() mutable {
        impl_->CaptureWorkerMain(std::move(p));
    });

    const bool started = startup_future.get();
    if (!started && impl_->capture_thread.joinable()) {
        impl_->capture_thread.join();
    }
    return started;
}

void CaptureNvencPipeline::Stop() {
    impl_->stop_capture_requested.store(true, std::memory_order_release);
    impl_->SignalWake();

    if (impl_->capture_thread.joinable()) {
        impl_->capture_thread.join();
    }
    impl_->running.store(false, std::memory_order_release);
}

void CaptureNvencPipeline::Shutdown() {
    Stop();

    impl_->shutting_down.store(true, std::memory_order_release);
    impl_->fg_poll_cv.notify_all();

    if (impl_->fg_poll_thread.joinable()) {
        impl_->fg_poll_thread.join();
    }

    if (impl_->wake_event) {
        CloseHandle(impl_->wake_event);
        impl_->wake_event = nullptr;
    }
    if (impl_->frame_arrived_event) {
        CloseHandle(impl_->frame_arrived_event);
        impl_->frame_arrived_event = nullptr;
    }

    impl_->on_packet = nullptr;
    impl_->on_stream_info = nullptr;
    impl_->on_foreground_changed = nullptr;
    impl_->initialized.store(false, std::memory_order_release);
}

void CaptureNvencPipeline::UpdateConfig(const AppConfig& config) {
    bool cursor_changed = false;
    bool desktop_changed = false;
    bool encoder_changed = false;
    {
        std::lock_guard<std::mutex> lock(impl_->config_mutex);
        cursor_changed = (impl_->config.capture_cursor != config.capture_cursor);
        desktop_changed = (impl_->config.allow_desktop_capture != config.allow_desktop_capture);
        encoder_changed =
            (impl_->config.resolution != config.resolution) ||
            (impl_->config.fps != config.fps) ||
            (impl_->config.bitrate_mbps != config.bitrate_mbps) ||
            (impl_->config.nvenc_preset != config.nvenc_preset) ||
            (impl_->config.b_frames != config.b_frames);

        impl_->config = config;
        impl_->active_preset = config.nvenc_preset;
    }

    if (cursor_changed) {
        impl_->cursor_update_requested.store(true, std::memory_order_release);
    }
    if (desktop_changed) {
        impl_->desktop_policy_changed.store(true, std::memory_order_release);
    }
    if (encoder_changed) {
        impl_->reconfigure_requested.store(true, std::memory_order_release);
    }
    if (cursor_changed || desktop_changed || encoder_changed) {
        impl_->SignalWake();
    }
}

bool CaptureNvencPipeline::StepDownPreset() {
    bool stepped = false;
    {
        std::lock_guard<std::mutex> lock(impl_->config_mutex);
        switch (impl_->active_preset) {
            case NvencPreset::P5:
                impl_->active_preset = NvencPreset::P4;
                stepped = true;
                break;
            case NvencPreset::P4:
                impl_->active_preset = NvencPreset::P3;
                stepped = true;
                break;
            case NvencPreset::P3:
                impl_->active_preset = NvencPreset::P2;
                stepped = true;
                break;
            case NvencPreset::P2:
                impl_->active_preset = NvencPreset::P1;
                stepped = true;
                break;
            case NvencPreset::P1:
            default:
                stepped = false;
                break;
        }
        if (stepped) {
            impl_->config.nvenc_preset = impl_->active_preset;
        }
    }

    if (stepped) {
        impl_->reconfigure_requested.store(true, std::memory_order_release);
        impl_->SignalWake();
    }
    return stepped;
}

void CaptureNvencPipeline::RequestForceIdr() {
    impl_->force_idr.store(true, std::memory_order_release);
    impl_->SignalWake();
}

ForegroundGameInfo CaptureNvencPipeline::GetForegroundGame() const {
    std::lock_guard<std::mutex> lock(impl_->fg_mutex);
    return impl_->foreground_info;
}

VideoStreamInfo CaptureNvencPipeline::GetStreamInfo() const {
    std::lock_guard<std::mutex> lock(impl_->stream_mutex);
    return impl_->stream_info;
}

RuntimeTelemetry CaptureNvencPipeline::GetVideoTelemetry() const {
    std::lock_guard<std::mutex> lock(impl_->telemetry_mutex);
    return impl_->telemetry;
}

bool CaptureNvencPipeline::IsRunning() const {
    return impl_->running.load(std::memory_order_acquire);
}

std::string CaptureNvencPipeline::GetLastError() const {
    std::lock_guard<std::mutex> lock(impl_->error_mutex);
    return impl_->last_error;
}

} // namespace nvclip
