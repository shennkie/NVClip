#include "hardware/hardware_guardrails.h"

#include <d3d11.h>
#include <dxgi1_6.h>
#include <objbase.h>
#include <wrl/client.h>

#include <ffnvcodec/nvEncodeAPI.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <iterator>
#include <sstream>
#include <string>
#include <vector>

namespace nvclip {
namespace {

constexpr uint32_t kNvidiaVendorId = 0x10DE;
constexpr int kMinNvidiaDriverMajor = 570;
constexpr double kHysteresisTriggerSeconds = 3.0;
constexpr double kHysteresisEpsilonSeconds = 1e-6;
constexpr uint64_t kLowRamThresholdMB = 2560;
constexpr double kVramPressureRatio = 0.92;
constexpr double kAvDriftThresholdMs = 40.0;
constexpr wchar_t kDisplayClassRegPath[] =
    L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}";

struct ScopedLibrary {
    HMODULE handle = nullptr;

    explicit ScopedLibrary(const char* name)
        : handle(LoadLibraryA(name)) {}

    ~ScopedLibrary() {
        if (handle) {
            FreeLibrary(handle);
        }
    }

    ScopedLibrary(const ScopedLibrary&) = delete;
    ScopedLibrary& operator=(const ScopedLibrary&) = delete;
};

struct ScopedComInit {
    bool initialized = false;

    explicit ScopedComInit(DWORD coinit) {
        const HRESULT hr = CoInitializeEx(nullptr, coinit);
        initialized = SUCCEEDED(hr);
    }

    ~ScopedComInit() {
        if (initialized) {
            CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;
};

std::string ToLowerAscii(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool ContainsAsciiInsensitive(const std::string& haystack, const char* needle) {
    const std::string lower_haystack = ToLowerAscii(haystack);
    const std::string lower_needle = ToLowerAscii(needle);
    return lower_haystack.find(lower_needle) != std::string::npos;
}

bool IsRtx40Or50DeviceId(uint32_t device_id) {
    // NVIDIA Ada Lovelace (RTX 40-series: AD102/103/104/106/107)
    const bool is_ada = (device_id >= 0x2680u && device_id <= 0x28FFu);
    // NVIDIA Blackwell (RTX 50-series: GB202/203/205/206/207)
    const bool is_blackwell = (device_id >= 0x2B80u && device_id <= 0x2EFFu);
    return is_ada || is_blackwell;
}

bool IsRtx40Or50Name(const std::string& gpu_name) {
    const std::string lower = ToLowerAscii(gpu_name);
    if (lower.find("ada generation") != std::string::npos ||
        lower.find("blackwell") != std::string::npos) {
        return true;
    }
    if (lower.find("rtx") != std::string::npos && lower.find("ada") != std::string::npos) {
        return true;
    }
    static constexpr const char* kModelPrefixes[] = {
        "rtx 405", "rtx 406", "rtx 407", "rtx 408", "rtx 409",
        "rtx 505", "rtx 506", "rtx 507", "rtx 508", "rtx 509",
        "rtx pro 4000", "rtx pro 5000", "rtx pro 6000"
    };
    for (const char* prefix : kModelPrefixes) {
        if (lower.find(prefix) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool IsRtx40Or50Gpu(uint32_t vendor_id, uint32_t device_id, const std::string& gpu_name) {
    if (vendor_id != kNvidiaVendorId) {
        return false;
    }
    return IsRtx40Or50DeviceId(device_id) || IsRtx40Or50Name(gpu_name);
}

// Converts Windows display driver string (e.g. "32.0.15.7216") into NVIDIA
// version (major=572, minor=16, formatted="572.16").
bool ParseWindowsDriverVersion(
    const std::string& raw_version,
    int& out_major,
    int& out_minor,
    std::string& out_formatted) {
    std::vector<int> parts;
    std::stringstream ss(raw_version);
    std::string segment;
    while (std::getline(ss, segment, '.')) {
        if (segment.empty()) {
            return false;
        }
        int val = 0;
        for (char c : segment) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                return false;
            }
            val = val * 10 + (c - '0');
        }
        parts.push_back(val);
    }

    if (parts.size() < 4) {
        return false;
    }

    const int third = parts[parts.size() - 2];
    const int fourth = parts[parts.size() - 1];
    if (third < 0 || fourth < 0 || fourth > 9999) {
        return false;
    }

    out_major = (third % 10) * 100 + (fourth / 100);
    out_minor = fourth % 100;

    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%d.%02d", out_major, out_minor);
    out_formatted = buf;
    return true;
}

std::string ReadRegStringValue(HKEY key, const wchar_t* value_name) {
    DWORD type = 0;
    DWORD byte_size = 0;
    if (RegQueryValueExW(key, value_name, nullptr, &type, nullptr, &byte_size) != ERROR_SUCCESS ||
        (type != REG_SZ && type != REG_EXPAND_SZ) ||
        byte_size < sizeof(wchar_t)) {
        return {};
    }

    std::wstring buf(byte_size / sizeof(wchar_t), L'\0');
    if (RegQueryValueExW(key, value_name, nullptr, &type, reinterpret_cast<LPBYTE>(buf.data()), &byte_size) != ERROR_SUCCESS) {
        return {};
    }

    while (!buf.empty() && buf.back() == L'\0') {
        buf.pop_back();
    }
    return WideToUtf8(buf);
}

bool QueryNvidiaDriverFromRegistry(
    uint32_t target_device_id,
    int& out_major,
    int& out_minor,
    std::string& out_formatted) {
    HKEY class_key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kDisplayClassRegPath, 0, KEY_READ, &class_key) != ERROR_SUCCESS) {
        return false;
    }

    char dev_token[32]{};
    std::snprintf(dev_token, sizeof(dev_token), "dev_%04x", static_cast<unsigned int>(target_device_id & 0xFFFFu));

    bool found_exact = false;
    int best_major = 0;
    int best_minor = 0;
    std::string best_str;

    for (DWORD index = 0;; ++index) {
        wchar_t subkey_name[128]{};
        DWORD subkey_len = static_cast<DWORD>(std::size(subkey_name));
        const LONG enum_res = RegEnumKeyExW(
            class_key, index, subkey_name, &subkey_len, nullptr, nullptr, nullptr, nullptr);
        if (enum_res == ERROR_NO_MORE_ITEMS) {
            break;
        }
        if (enum_res != ERROR_SUCCESS) {
            continue;
        }

        // Standard adapter subkeys are 4 digits (e.g. "0000", "0001")
        if (subkey_len != 4 ||
            !std::iswdigit(subkey_name[0]) ||
            !std::iswdigit(subkey_name[1]) ||
            !std::iswdigit(subkey_name[2]) ||
            !std::iswdigit(subkey_name[3])) {
            continue;
        }

        HKEY adapter_key = nullptr;
        if (RegOpenKeyExW(class_key, subkey_name, 0, KEY_READ, &adapter_key) != ERROR_SUCCESS) {
            continue;
        }

        const std::string matching_id = ReadRegStringValue(adapter_key, L"MatchingDeviceId");
        const std::string provider = ReadRegStringValue(adapter_key, L"ProviderName");
        const std::string desc = ReadRegStringValue(adapter_key, L"DriverDesc");
        const std::string driver_ver = ReadRegStringValue(adapter_key, L"DriverVersion");
        RegCloseKey(adapter_key);

        const bool is_nvidia_entry =
            ContainsAsciiInsensitive(matching_id, "ven_10de") ||
            ContainsAsciiInsensitive(provider, "nvidia") ||
            ContainsAsciiInsensitive(desc, "nvidia");

        if (!is_nvidia_entry || driver_ver.empty()) {
            continue;
        }

        int maj = 0;
        int min = 0;
        std::string fmt;
        if (!ParseWindowsDriverVersion(driver_ver, maj, min, fmt)) {
            continue;
        }

        const bool exact_dev =
            (target_device_id != 0) && ContainsAsciiInsensitive(matching_id, dev_token);

        const bool better_version =
            (maj > best_major) || (maj == best_major && min > best_minor);

        if ((exact_dev && !found_exact) ||
            (exact_dev == found_exact && better_version)) {
            found_exact = exact_dev;
            best_major = maj;
            best_minor = min;
            best_str = fmt;
        }
    }

    RegCloseKey(class_key);

    if (best_major <= 0) {
        return false;
    }

    out_major = best_major;
    out_minor = best_minor;
    out_formatted = best_str;
    return true;
}

bool QueryDriverFromDxgiUmd(
    IDXGIAdapter1* adapter,
    int& out_major,
    int& out_minor,
    std::string& out_formatted) {
    if (!adapter) {
        return false;
    }
    LARGE_INTEGER umd_version{};
    if (FAILED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_version))) {
        return false;
    }

    const int p1 = static_cast<int>(HIWORD(static_cast<DWORD>(umd_version.HighPart)));
    const int p2 = static_cast<int>(LOWORD(static_cast<DWORD>(umd_version.HighPart)));
    const int p3 = static_cast<int>(HIWORD(static_cast<DWORD>(umd_version.LowPart)));
    const int p4 = static_cast<int>(LOWORD(static_cast<DWORD>(umd_version.LowPart)));

    char raw_buf[64]{};
    std::snprintf(raw_buf, sizeof(raw_buf), "%d.%d.%d.%d", p1, p2, p3, p4);
    return ParseWindowsDriverVersion(raw_buf, out_major, out_minor, out_formatted);
}

bool CheckRuntimeNvencAv1(
    IDXGIAdapter1* nvidia_adapter,
    uint32_t& out_api_major,
    uint32_t& out_api_minor) {
    out_api_major = 0;
    out_api_minor = 0;

    ScopedLibrary nvenc_lib("nvEncodeAPI64.dll");
    if (!nvenc_lib.handle) {
        return false;
    }

    using PfnGetMaxVer = decltype(&NvEncodeAPIGetMaxSupportedVersion);
    using PfnCreateInstance = decltype(&NvEncodeAPICreateInstance);

    auto get_max_ver = reinterpret_cast<PfnGetMaxVer>(
        GetProcAddress(nvenc_lib.handle, "NvEncodeAPIGetMaxSupportedVersion"));
    if (get_max_ver) {
        uint32_t packed_ver = 0;
        if (get_max_ver(&packed_ver) == NV_ENC_SUCCESS) {
            out_api_major = packed_ver >> 4;
            out_api_minor = packed_ver & 0x0Fu;
        }
    }

    auto create_instance = reinterpret_cast<PfnCreateInstance>(
        GetProcAddress(nvenc_lib.handle, "NvEncodeAPICreateInstance"));
    if (!create_instance) {
        return false;
    }

    NV_ENCODE_API_FUNCTION_LIST fn_list{};
    fn_list.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (create_instance(&fn_list) != NV_ENC_SUCCESS ||
        !fn_list.nvEncOpenEncodeSessionEx ||
        !fn_list.nvEncGetEncodeGUIDCount ||
        !fn_list.nvEncGetEncodeGUIDs ||
        !fn_list.nvEncDestroyEncoder) {
        return false;
    }

    if (!nvidia_adapter) {
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context;
    const D3D_FEATURE_LEVEL feature_levels[] = {D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL chosen_level = D3D_FEATURE_LEVEL_11_0;

    const HRESULT hr = D3D11CreateDevice(
        nvidia_adapter,
        D3D_DRIVER_TYPE_UNKNOWN,
        nullptr,
        0,
        feature_levels,
        1,
        D3D11_SDK_VERSION,
        &d3d_device,
        &chosen_level,
        &d3d_context);

    if (FAILED(hr) || !d3d_device) {
        return false;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session_params{};
    session_params.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session_params.deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    session_params.device = d3d_device.Get();
    session_params.apiVersion = NVENCAPI_VERSION;

    void* encoder = nullptr;
    if (fn_list.nvEncOpenEncodeSessionEx(&session_params, &encoder) != NV_ENC_SUCCESS || !encoder) {
        return false;
    }

    bool av1_supported = false;
    uint32_t guid_count = 0;
    if (fn_list.nvEncGetEncodeGUIDCount(encoder, &guid_count) == NV_ENC_SUCCESS && guid_count > 0) {
        std::vector<GUID> guids(guid_count);
        uint32_t actual_count = 0;
        if (fn_list.nvEncGetEncodeGUIDs(encoder, guids.data(), guid_count, &actual_count) == NV_ENC_SUCCESS) {
            for (uint32_t i = 0; i < actual_count && i < guids.size(); ++i) {
                if (IsEqualGUID(guids[i], NV_ENC_CODEC_AV1_GUID)) {
                    av1_supported = true;
                    break;
                }
            }
        }
    }

    fn_list.nvEncDestroyEncoder(encoder);
    return av1_supported;
}

void QueryRamStatus(uint64_t& out_total_mb, uint64_t& out_available_mb) {
    out_total_mb = 0;
    out_available_mb = 0;
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        out_total_mb = mem.ullTotalPhys / (1024ULL * 1024ULL);
        out_available_mb = mem.ullAvailPhys / (1024ULL * 1024ULL);
    }
}

std::vector<Microsoft::WRL::ComPtr<IDXGIAdapter1>> EnumerateHardwareAdapters(IDXGIFactory4* factory4) {
    std::vector<Microsoft::WRL::ComPtr<IDXGIAdapter1>> adapters;
    if (!factory4) {
        return adapters;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory6> factory6;
    if (SUCCEEDED(factory4->QueryInterface(IID_PPV_ARGS(&factory6))) && factory6) {
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            if (factory6->EnumAdapterByGpuPreference(
                    i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!adapter) {
                continue;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                adapters.push_back(std::move(adapter));
            }
        }
    }

    if (adapters.empty()) {
        for (UINT i = 0;; ++i) {
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
            if (factory4->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!adapter) {
                continue;
            }
            DXGI_ADAPTER_DESC1 desc{};
            if (SUCCEEDED(adapter->GetDesc1(&desc)) && (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                adapters.push_back(std::move(adapter));
            }
        }
    }

    return adapters;
}

Microsoft::WRL::ComPtr<IDXGIAdapter1> SelectBestAdapter(
    const std::vector<Microsoft::WRL::ComPtr<IDXGIAdapter1>>& adapters,
    DXGI_ADAPTER_DESC1& out_desc) {
    Microsoft::WRL::ComPtr<IDXGIAdapter1> best_nvidia;
    DXGI_ADAPTER_DESC1 best_nvidia_desc{};
    bool best_nvidia_is_40_50 = false;

    Microsoft::WRL::ComPtr<IDXGIAdapter1> best_any;
    DXGI_ADAPTER_DESC1 best_any_desc{};

    for (const auto& adapter : adapters) {
        DXGI_ADAPTER_DESC1 desc{};
        if (FAILED(adapter->GetDesc1(&desc))) {
            continue;
        }
        const std::string name = WideToUtf8(desc.Description);

        if (!best_any || desc.DedicatedVideoMemory > best_any_desc.DedicatedVideoMemory) {
            best_any = adapter;
            best_any_desc = desc;
        }

        if (desc.VendorId == kNvidiaVendorId) {
            const bool is_40_50 = IsRtx40Or50Gpu(desc.VendorId, desc.DeviceId, name);
            const bool better =
                !best_nvidia ||
                (is_40_50 && !best_nvidia_is_40_50) ||
                (is_40_50 == best_nvidia_is_40_50 &&
                 desc.DedicatedVideoMemory > best_nvidia_desc.DedicatedVideoMemory);
            if (better) {
                best_nvidia = adapter;
                best_nvidia_desc = desc;
                best_nvidia_is_40_50 = is_40_50;
            }
        }
    }

    if (best_nvidia) {
        out_desc = best_nvidia_desc;
        return best_nvidia;
    }

    out_desc = best_any_desc;
    return best_any;
}

bool DetectHdrAcrossAdapters(const std::vector<Microsoft::WRL::ComPtr<IDXGIAdapter1>>& adapters) {
    for (const auto& adapter : adapters) {
        for (UINT output_idx = 0;; ++output_idx) {
            Microsoft::WRL::ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(output_idx, &output) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            if (!output) {
                continue;
            }
            Microsoft::WRL::ComPtr<IDXGIOutput6> output6;
            if (SUCCEEDED(output.As(&output6)) && output6) {
                DXGI_OUTPUT_DESC1 out_desc{};
                if (SUCCEEDED(output6->GetDesc1(&out_desc)) &&
                    out_desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                    return true;
                }
            }
        }
    }
    return false;
}

void QueryAdapterVram(
    IDXGIAdapter1* adapter,
    const DXGI_ADAPTER_DESC1& desc,
    uint64_t& out_total_mb,
    uint64_t& out_used_mb,
    uint64_t& out_budget_mb) {
    out_total_mb = desc.DedicatedVideoMemory / (1024ULL * 1024ULL);
    out_used_mb = 0;
    out_budget_mb = out_total_mb;

    if (!adapter) {
        return;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter3;
    if (SUCCEEDED(adapter->QueryInterface(IID_PPV_ARGS(&adapter3))) && adapter3) {
        DXGI_QUERY_VIDEO_MEMORY_INFO vram_info{};
        if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &vram_info))) {
            out_used_mb = vram_info.CurrentUsage / (1024ULL * 1024ULL);
            const uint64_t budget_mb = vram_info.Budget / (1024ULL * 1024ULL);
            if (budget_mb > 0) {
                out_budget_mb = budget_mb;
            }
        }
    }
}

std::string BuildHdrWarning(bool hdr_active) {
    if (!hdr_active) {
        return {};
    }
    return "Windows HDR is turned on. Clips may look washed out unless you turn off HDR in Windows Display Settings.";
}

} // namespace

HardwareGuardrails::HardwareGuardrails() = default;

HardwareGuardrails::~HardwareGuardrails() {
    StopMonitor();
}

HardwareProfile HardwareGuardrails::ProbeHardware() {
    HardwareProfile profile{};

    QueryRamStatus(profile.total_ram_mb, profile.available_ram_mb);
    profile.safe_replay_ram_mb = ComputeSafeReplayRamMB(profile.total_ram_mb, profile.available_ram_mb);

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4))) && factory4) {
        const auto adapters = EnumerateHardwareAdapters(factory4.Get());
        DXGI_ADAPTER_DESC1 best_desc{};
        Microsoft::WRL::ComPtr<IDXGIAdapter1> best_adapter = SelectBestAdapter(adapters, best_desc);

        if (best_adapter) {
            profile.gpu_name = WideToUtf8(best_desc.Description);
            profile.gpu_vendor_id = best_desc.VendorId;
            profile.gpu_device_id = best_desc.DeviceId;
            profile.is_nvidia = (best_desc.VendorId == kNvidiaVendorId);
            profile.is_rtx_40_or_50 = IsRtx40Or50Gpu(best_desc.VendorId, best_desc.DeviceId, profile.gpu_name);

            QueryAdapterVram(
                best_adapter.Get(),
                best_desc,
                profile.total_vram_mb,
                profile.used_vram_mb,
                profile.budget_vram_mb);

            if (profile.is_nvidia) {
                bool got_driver = QueryNvidiaDriverFromRegistry(
                    profile.gpu_device_id,
                    profile.driver_major,
                    profile.driver_minor,
                    profile.driver_version_str);
                if (!got_driver) {
                    got_driver = QueryDriverFromDxgiUmd(
                        best_adapter.Get(),
                        profile.driver_major,
                        profile.driver_minor,
                        profile.driver_version_str);
                }
                profile.driver_meets_minimum =
                    got_driver && (profile.driver_major >= kMinNvidiaDriverMajor);

                profile.av1_nvenc_supported = CheckRuntimeNvencAv1(
                    best_adapter.Get(),
                    profile.nvenc_api_major,
                    profile.nvenc_api_minor);
            }
        }

        profile.hdr_active = DetectHdrAcrossAdapters(adapters);
        profile.hdr_warning = BuildHdrWarning(profile.hdr_active);
    }

    profile.hardware_eligible =
        profile.is_nvidia &&
        profile.is_rtx_40_or_50 &&
        profile.driver_meets_minimum &&
        profile.av1_nvenc_supported;

    if (!profile.hardware_eligible) {
        if (!profile.is_nvidia) {
            const std::string detected = profile.gpu_name.empty() ? "No compatible GPU detected" : profile.gpu_name;
            profile.blocking_reason =
                "NVClip requires an NVIDIA GeForce RTX 40-series or 50-series GPU for hardware AV1 recording. Detected GPU: " +
                detected + ".";
        } else if (!profile.is_rtx_40_or_50) {
            profile.blocking_reason =
                "Your GPU (" + profile.gpu_name +
                ") does not include a hardware AV1 encoder. NVClip requires an NVIDIA RTX 40-series or 50-series GPU.";
        } else if (!profile.driver_meets_minimum) {
            const std::string ver = profile.driver_version_str.empty() ? "unknown" : profile.driver_version_str;
            profile.blocking_reason =
                "Your NVIDIA driver (" + ver +
                ") is older than the required 570.00 version. Please update your NVIDIA driver to 570.00 or newer.";
        } else {
            profile.blocking_reason =
                "NVIDIA AV1 hardware encoding (nvEncodeAPI64.dll) could not be initialized. Please reinstall or update your NVIDIA driver to version 570.00 or newer.";
        }
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        latest_profile_ = profile;
    }

    return profile;
}

uint64_t HardwareGuardrails::ComputeSafeReplayRamMB(uint64_t total_ram_mb, uint64_t available_ram_mb) {
    const uint64_t fifteen_percent_total = (total_ram_mb * 15ULL) / 100ULL;
    const uint64_t available_after_reserve =
        (available_ram_mb > kOsRamReserveMB) ? (available_ram_mb - kOsRamReserveMB) : 0ULL;
    return std::min(fifteen_percent_total, available_after_reserve);
}

double HardwareGuardrails::ComputeBitrateMBPerMin(int bitrate_mbps) {
    if (bitrate_mbps <= 0) {
        return 0.0;
    }
    return static_cast<double>(bitrate_mbps) * 7.5;
}

double HardwareGuardrails::ComputeFrameBudgetMs(int fps) {
    if (fps <= 0) {
        return 1000.0 / 60.0;
    }
    return 1000.0 / static_cast<double>(fps);
}

int HardwareGuardrails::RecommendedBitrateMbps(
    ResolutionPreset resolution,
    int fps,
    int replay_minutes,
    uint64_t safe_ram_mb) {
    const int clamped_fps = std::clamp(fps, 30, 240);

    double base = 24.0;
    switch (resolution) {
        case ResolutionPreset::HD_720p:
            base = 10.0;
            break;
        case ResolutionPreset::FHD_1080p:
            base = 18.0;
            break;
        case ResolutionPreset::QHD_1440p:
            base = 28.0;
            break;
        case ResolutionPreset::UHD_4K:
            base = 45.0;
            break;
        case ResolutionPreset::MatchGame:
        default:
            base = 24.0;
            break;
    }

    const double mult = std::pow(static_cast<double>(clamped_fps) / 60.0, 0.70);
    double rec = base * mult;

    if (replay_minutes > 0 && safe_ram_mb > 0) {
        const double ram_cap_mbps =
            (static_cast<double>(safe_ram_mb) * 0.70) /
            (static_cast<double>(replay_minutes) * 7.5);
        rec = std::min(rec, ram_cap_mbps);
    }

    return std::clamp(static_cast<int>(std::lround(rec)), 5, 80);
}

AppConfig HardwareGuardrails::ComputeAutoFitConfig(const AppConfig& current, const HardwareProfile& hw) {
    AppConfig fitted = current;

    fitted.replay_minutes = std::clamp(fitted.replay_minutes, kMinReplayMinutes, kMaxReplayMinutes);
    if (fitted.fps <= 0) {
        fitted.fps = 60;
    } else {
        fitted.fps = std::clamp(fitted.fps, 30, 240);
    }

    if (fitted.bitrate_mbps < 5) {
        fitted.bitrate_mbps = 5;
    }

    uint64_t safe_mb = hw.safe_replay_ram_mb;
    if (safe_mb == 0 && hw.total_ram_mb > 0) {
        safe_mb = ComputeSafeReplayRamMB(hw.total_ram_mb, hw.available_ram_mb);
    }

    // Respect GPU VRAM headroom on 8 GB cards or high VRAM pressure
    const uint64_t vram_budget = (hw.budget_vram_mb > 0) ? hw.budget_vram_mb : hw.total_vram_mb;
    const bool tight_vram =
        (hw.total_vram_mb > 0 && hw.total_vram_mb <= 8192) ||
        (vram_budget > 0 && static_cast<double>(hw.used_vram_mb) >= 0.85 * static_cast<double>(vram_budget));

    if (tight_vram) {
        if (fitted.resolution == ResolutionPreset::UHD_4K) {
            fitted.resolution = ResolutionPreset::FHD_1080p;
        } else if (fitted.resolution == ResolutionPreset::QHD_1440p && hw.total_vram_mb <= 8192) {
            fitted.resolution = ResolutionPreset::FHD_1080p;
        }
        if (fitted.fps > 60) {
            fitted.fps = 60;
        }
        if (static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P3)) {
            fitted.nvenc_preset = NvencPreset::P3;
        }
    }

    if (fitted.fps >= 144 && static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P2)) {
        fitted.nvenc_preset = NvencPreset::P2;
    } else if (fitted.fps >= 120 && static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P3)) {
        fitted.nvenc_preset = NvencPreset::P3;
    }
    if (fitted.resolution == ResolutionPreset::UHD_4K &&
        fitted.fps >= 120 &&
        static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P2)) {
        fitted.nvenc_preset = NvencPreset::P2;
    }

    if (safe_mb == 0) {
        fitted.replay_minutes = kMinReplayMinutes;
        fitted.bitrate_mbps = 8;
        fitted.resolution = ResolutionPreset::HD_720p;
        fitted.fps = 30;
        fitted.nvenc_preset = NvencPreset::P1;
        return fitted;
    }

    const double target_ram_mb = static_cast<double>(safe_mb) * 0.68;
    auto current_estimate_mb = [&]() {
        return ComputeBitrateMBPerMin(fitted.bitrate_mbps) * static_cast<double>(fitted.replay_minutes);
    };

    // 1. Step bitrate down toward 12 Mbps if over ~68% of safe budget
    while (current_estimate_mb() > target_ram_mb && fitted.bitrate_mbps > 12) {
        fitted.bitrate_mbps = std::max(12, fitted.bitrate_mbps - 2);
    }

    // 2. Step replay duration down toward 1 minute
    while (current_estimate_mb() > target_ram_mb && fitted.replay_minutes > kMinReplayMinutes) {
        --fitted.replay_minutes;
    }

    // 3. If still over budget (very tight system RAM), lower bitrate further
    while (current_estimate_mb() > target_ram_mb && fitted.bitrate_mbps > 1) {
        --fitted.bitrate_mbps;
    }

    // Keep resolution, FPS, and preset matched to the resulting bitrate
    if (fitted.bitrate_mbps < 10) {
        if (fitted.resolution == ResolutionPreset::UHD_4K ||
            fitted.resolution == ResolutionPreset::QHD_1440p ||
            fitted.resolution == ResolutionPreset::MatchGame) {
            fitted.resolution = (fitted.bitrate_mbps < 8)
                ? ResolutionPreset::HD_720p
                : ResolutionPreset::FHD_1080p;
        }
        if (fitted.bitrate_mbps < 8) {
            fitted.fps = 30;
            fitted.nvenc_preset = NvencPreset::P1;
        } else {
            fitted.fps = std::min(fitted.fps, 60);
            if (static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P2)) {
                fitted.nvenc_preset = NvencPreset::P2;
            }
        }
    } else if (fitted.bitrate_mbps < 18) {
        if (fitted.resolution == ResolutionPreset::UHD_4K) {
            fitted.resolution = ResolutionPreset::QHD_1440p;
        }
        fitted.fps = std::min(fitted.fps, 60);
        if (static_cast<int>(fitted.nvenc_preset) > static_cast<int>(NvencPreset::P3)) {
            fitted.nvenc_preset = NvencPreset::P3;
        }
    }

    return fitted;
}

GuardrailStatus HardwareGuardrails::EvaluateConfig(
    const AppConfig& config,
    const HardwareProfile& hw,
    bool elevated_game,
    bool monitor_fallback,
    bool audio_fallback) const {
    GuardrailStatus status{};

    status.bitrate_mb_per_min = ComputeBitrateMBPerMin(config.bitrate_mbps);
    const int minutes = std::max(0, config.replay_minutes);
    status.estimated_replay_mb = status.bitrate_mb_per_min * static_cast<double>(minutes);

    uint64_t safe_mb = hw.safe_replay_ram_mb;
    if (safe_mb == 0 && hw.total_ram_mb > 0) {
        safe_mb = ComputeSafeReplayRamMB(hw.total_ram_mb, hw.available_ram_mb);
    }
    status.safe_ram_budget_mb = safe_mb;
    status.target_frame_budget_ms = ComputeFrameBudgetMs(config.fps);

    if (safe_mb == 0) {
        if (hw.total_ram_mb > 0 && status.estimated_replay_mb > 0.0) {
            status.ram_exceeds_safe_budget = true;
        }
    } else {
        const double ratio = status.estimated_replay_mb / static_cast<double>(safe_mb);
        if (ratio > 1.0) {
            status.ram_exceeds_safe_budget = true;
        } else if (ratio > 0.75) {
            status.ram_in_amber_zone = true;
        }
    }

    const uint64_t vram_budget = (hw.budget_vram_mb > 0) ? hw.budget_vram_mb : hw.total_vram_mb;
    if (vram_budget > 0 &&
        static_cast<double>(hw.used_vram_mb) >= kVramPressureRatio * static_cast<double>(vram_budget)) {
        status.vram_pressure = true;
    }

    status.hdr_warning_active = hw.hdr_active;
    status.elevated_game_warning = elevated_game;
    status.monitor_fallback_active = monitor_fallback;
    status.audio_fallback_active = audio_fallback;

    const bool hardware_blocked = !hw.hardware_eligible && !hw.blocking_reason.empty();

    if (hardware_blocked) {
        status.level = HealthLevel::Red;
        status.summary = hw.blocking_reason;
        status.fix_tip = "NVClip requires an NVIDIA RTX 40/50 GPU with driver 570.00 or newer.";
    } else if (status.ram_exceeds_safe_budget) {
        status.level = HealthLevel::Red;
        status.summary = "Replay buffer needs more memory than your safe RAM limit allows.";
        status.fix_tip = "Lower your Replay Timer or Bitrate, or click Auto-Fit.";
    } else if (status.vram_pressure) {
        status.level = HealthLevel::Red;
        status.summary = "Graphics memory (VRAM) is nearly full.";
        status.fix_tip = "Lower in-game texture quality or reduce capture resolution.";
    } else if (status.ram_in_amber_zone) {
        status.level = HealthLevel::Amber;
        status.summary = "Replay buffer is using over 75% of your safe memory budget.";
        status.fix_tip = "Consider lowering your Replay Timer or Bitrate, or click Auto-Fit.";
    } else if (status.elevated_game_warning) {
        status.level = HealthLevel::Amber;
        status.summary = "Game is running as Administrator; global save hotkeys may be blocked.";
        status.fix_tip = "Use the Save Replay button in NVClip, or run the game without Administrator rights.";
    } else if (status.monitor_fallback_active) {
        status.level = HealthLevel::Amber;
        status.summary = "Using full-monitor capture fallback instead of direct game window capture.";
        status.fix_tip = "This happens automatically for some protected or exclusive full-screen games.";
    } else if (status.audio_fallback_active) {
        status.level = HealthLevel::Amber;
        status.summary = "Using system-wide audio capture because game-only audio was unavailable.";
        status.fix_tip = "Other desktop sounds may be included in the Game audio track.";
    } else if (status.hdr_warning_active) {
        status.level = HealthLevel::Amber;
        status.summary = !hw.hdr_warning.empty()
            ? hw.hdr_warning
            : "Windows HDR is turned on; SDR clips may look washed out.";
        status.fix_tip = "Turn off HDR in Windows Display Settings for accurate colors.";
    } else {
        status.level = HealthLevel::Green;
        status.summary = "All systems healthy and within safe memory limits.";
        status.fix_tip.clear();
    }

    return status;
}

void HardwareGuardrails::StartMonitor(
    std::function<RuntimeTelemetry()> telemetry_cb,
    std::function<void(const HardwareProfile&, const BottleneckAlert&)> on_tick_cb) {
    StopMonitor();
    stop_requested_.store(false, std::memory_order_release);
    monitor_thread_ = std::thread(
        &HardwareGuardrails::MonitorLoop,
        this,
        std::move(telemetry_cb),
        std::move(on_tick_cb));
}

void HardwareGuardrails::StopMonitor() {
    stop_requested_.store(true, std::memory_order_release);
    monitor_cv_.notify_all();
    if (monitor_thread_.joinable()) {
        monitor_thread_.join();
    }
}

BottleneckAlert HardwareGuardrails::TickHealthCheck(
    const RuntimeTelemetry& telemetry,
    const HardwareProfile& hw,
    double dt_seconds,
    double target_frame_budget_ms) {
    const double dt = (dt_seconds > 0.0) ? dt_seconds : 0.0;
    const double budget_ms = (target_frame_budget_ms > 0.0) ? target_frame_budget_ms : (1000.0 / 60.0);

    std::lock_guard<std::mutex> lock(state_mutex_);

    uint64_t late_delta = 0;
    uint64_t total_delta = 0;
    if (has_prev_telemetry_) {
        late_delta = (telemetry.late_capture_frames >= prev_late_capture_frames_)
            ? (telemetry.late_capture_frames - prev_late_capture_frames_)
            : telemetry.late_capture_frames;
        total_delta = (telemetry.total_frames_captured >= prev_total_frames_captured_)
            ? (telemetry.total_frames_captured - prev_total_frames_captured_)
            : telemetry.total_frames_captured;
    } else {
        late_delta = telemetry.late_capture_frames;
        total_delta = telemetry.total_frames_captured;
        has_prev_telemetry_ = true;
    }
    prev_late_capture_frames_ = telemetry.late_capture_frames;
    prev_total_frames_captured_ = telemetry.total_frames_captured;

    const double late_rate_per_sec = (dt > 0.0) ? (static_cast<double>(late_delta) / dt) : 0.0;
    const double late_ratio = (total_delta > 0)
        ? (static_cast<double>(late_delta) / static_cast<double>(total_delta))
        : 0.0;

    const bool late_capture_overload =
        (late_delta >= 2) && (late_rate_per_sec >= 3.0 || late_ratio >= 0.05);
    const bool encode_overload =
        (telemetry.avg_encode_latency_ms > budget_ms);
    const bool ram_overload =
        (hw.total_ram_mb > 0) && (hw.available_ram_mb <= kLowRamThresholdMB);

    const uint64_t vram_budget = (hw.budget_vram_mb > 0) ? hw.budget_vram_mb : hw.total_vram_mb;
    const bool vram_overload =
        (vram_budget > 0) &&
        (static_cast<double>(hw.used_vram_mb) >= kVramPressureRatio * static_cast<double>(vram_budget));

    const bool av_drift_overload =
        (std::abs(telemetry.av_clock_drift_ms) > kAvDriftThresholdMs);

    const bool any_overload =
        encode_overload || late_capture_overload || vram_overload || ram_overload || av_drift_overload;

    BottleneckAlert alert{};
    if (any_overload) {
        overload_seconds_ += dt;
        alert.continuous_seconds = overload_seconds_;

        if (overload_seconds_ + kHysteresisEpsilonSeconds >= kHysteresisTriggerSeconds) {
            alert.active = true;

            if (encode_overload) {
                alert.severity = HealthLevel::Red;
                alert.category = "Encoder Overload";
                alert.message = "Video encoding is taking longer than your frame rate budget, which can cause stutter.";
                alert.fix_tip = "Lower the NVENC preset (for example P3 to P2) or drop your recording FPS or resolution.";
                if (!step_down_emitted_for_event_) {
                    alert.auto_step_down_triggered = true;
                    step_down_emitted_for_event_ = true;
                }
            } else if (late_capture_overload) {
                alert.severity = HealthLevel::Red;
                alert.category = "Capture Lag";
                alert.message = "Your GPU is falling behind capturing game frames in real time.";
                alert.fix_tip = "Lower your game graphics settings, cap your in-game frame rate, or set capture FPS to 60.";
            } else if (vram_overload) {
                alert.severity = HealthLevel::Red;
                alert.category = "VRAM Pressure";
                alert.message = "Graphics memory (VRAM) is nearly full, which can slow down your game and recording.";
                alert.fix_tip = "Lower in-game texture quality or reduce capture resolution to free up VRAM.";
            } else if (ram_overload) {
                alert.severity = HealthLevel::Red;
                alert.category = "Low System RAM";
                alert.message = "System memory (RAM) is running low while keeping your replay buffer in memory.";
                alert.fix_tip = "Shorten the Replay Timer, lower bitrate, or click Auto-Fit to free up system memory.";
            } else {
                alert.severity = HealthLevel::Amber;
                alert.category = "Audio Sync Drift";
                alert.message = "Audio and video timing are drifting apart slightly.";
                alert.fix_tip = "Verify your Windows audio devices are set to 48 kHz, or toggle Instant Replay off and on.";
            }
        } else {
            alert.active = false;
            alert.severity = HealthLevel::Green;
        }
    } else {
        overload_seconds_ = 0.0;
        step_down_emitted_for_event_ = false;
        alert.active = false;
        alert.severity = HealthLevel::Green;
        alert.continuous_seconds = 0.0;
    }

    latest_alert_ = alert;
    return alert;
}

HardwareProfile HardwareGuardrails::GetLatestProfile() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return latest_profile_;
}

BottleneckAlert HardwareGuardrails::GetLatestAlert() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    return latest_alert_;
}

HealthLevel HardwareGuardrails::GetOverallHealth() const {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!latest_profile_.hardware_eligible && !latest_profile_.blocking_reason.empty()) {
        return HealthLevel::Red;
    }
    if (latest_alert_.active) {
        return latest_alert_.severity;
    }
    const uint64_t vram_budget = (latest_profile_.budget_vram_mb > 0)
        ? latest_profile_.budget_vram_mb
        : latest_profile_.total_vram_mb;
    if (vram_budget > 0 &&
        static_cast<double>(latest_profile_.used_vram_mb) >= kVramPressureRatio * static_cast<double>(vram_budget)) {
        return HealthLevel::Red;
    }
    if (latest_profile_.total_ram_mb > 0 && latest_profile_.available_ram_mb <= kLowRamThresholdMB) {
        return HealthLevel::Red;
    }
    if (latest_profile_.hdr_active) {
        return HealthLevel::Amber;
    }
    return HealthLevel::Green;
}

void HardwareGuardrails::MonitorLoop(
    std::function<RuntimeTelemetry()> telemetry_cb,
    std::function<void(const HardwareProfile&, const BottleneckAlert&)> on_tick_cb) {
    ScopedComInit com_init(COINIT_MULTITHREADED);
    auto last_tick = std::chrono::steady_clock::now();

    while (!stop_requested_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lock(monitor_mutex_);
            monitor_cv_.wait_for(
                lock,
                std::chrono::seconds(1),
                [this]() { return stop_requested_.load(std::memory_order_acquire); });
        }

        if (stop_requested_.load(std::memory_order_acquire)) {
            break;
        }

        const auto now = std::chrono::steady_clock::now();
        const double dt_seconds = std::chrono::duration<double>(now - last_tick).count();
        last_tick = now;

        HardwareProfile hw_snapshot;
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            hw_snapshot = latest_profile_;
        }

        RefreshLiveMetrics(hw_snapshot);

        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            latest_profile_.total_ram_mb = hw_snapshot.total_ram_mb;
            latest_profile_.available_ram_mb = hw_snapshot.available_ram_mb;
            latest_profile_.safe_replay_ram_mb = hw_snapshot.safe_replay_ram_mb;
            latest_profile_.total_vram_mb = hw_snapshot.total_vram_mb;
            latest_profile_.used_vram_mb = hw_snapshot.used_vram_mb;
            latest_profile_.budget_vram_mb = hw_snapshot.budget_vram_mb;
            latest_profile_.hdr_active = hw_snapshot.hdr_active;
            latest_profile_.hdr_warning = hw_snapshot.hdr_warning;
            hw_snapshot = latest_profile_;
        }

        RuntimeTelemetry tel{};
        if (telemetry_cb) {
            tel = telemetry_cb();
        }

        const BottleneckAlert alert = TickHealthCheck(tel, hw_snapshot, dt_seconds);

        if (on_tick_cb) {
            on_tick_cb(hw_snapshot, alert);
        }
    }
}

void HardwareGuardrails::RefreshLiveMetrics(HardwareProfile& profile) {
    QueryRamStatus(profile.total_ram_mb, profile.available_ram_mb);
    profile.safe_replay_ram_mb = ComputeSafeReplayRamMB(profile.total_ram_mb, profile.available_ram_mb);

    Microsoft::WRL::ComPtr<IDXGIFactory4> factory4;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory4))) && factory4) {
        const auto adapters = EnumerateHardwareAdapters(factory4.Get());
        DXGI_ADAPTER_DESC1 best_desc{};
        Microsoft::WRL::ComPtr<IDXGIAdapter1> best_adapter = SelectBestAdapter(adapters, best_desc);
        if (best_adapter) {
            QueryAdapterVram(
                best_adapter.Get(),
                best_desc,
                profile.total_vram_mb,
                profile.used_vram_mb,
                profile.budget_vram_mb);
        }
        profile.hdr_active = DetectHdrAcrossAdapters(adapters);
        profile.hdr_warning = BuildHdrWarning(profile.hdr_active);
    }
}

} // namespace nvclip
