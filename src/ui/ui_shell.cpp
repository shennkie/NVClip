#include "ui/ui_shell.h"
#include "hardware/hardware_guardrails.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <d3d11.h>
#include <dwmapi.h>
#include <dxgi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <mpv/client.h>
#include <nlohmann/json.hpp>

#include "imgui.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_win32.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace nvclip {

namespace {

constexpr UINT_PTR kUiTimerId = 1;
constexpr UINT kUiTimerIntervalMs = 250;
constexpr int kSaveHotkeyId = 1;

constexpr UINT kMsgSnapshotUpdated = WM_APP + 101;
constexpr UINT kMsgClipSaved = WM_APP + 102;
constexpr UINT kMsgMpvClicked = WM_APP + 103;
constexpr UINT kMsgTrayIcon = WM_APP + 104;

constexpr UINT kTrayIconId = 1;
constexpr UINT_PTR kMenuOpenId = 4001;
constexpr UINT_PTR kMenuSaveReplayId = 4002;
constexpr UINT_PTR kMenuExitId = 4003;

constexpr wchar_t kMpvHostClassName[] = L"NVClipMpvHostWindowClass";
constexpr DWORD kDwmUseImmersiveDarkMode = 20;

// Theme colors (NVIDIA-inspired dark UI)
const ImVec4 kColBgMain(0.071f, 0.078f, 0.090f, 1.0f);       // #121417
const ImVec4 kColBgPanel(0.098f, 0.110f, 0.129f, 1.0f);      // #191C21
const ImVec4 kColBgCard(0.125f, 0.141f, 0.169f, 1.0f);       // #20242B
const ImVec4 kColBorder(0.180f, 0.204f, 0.243f, 1.0f);       // #2E343E
const ImVec4 kColNvGreen(0.463f, 0.725f, 0.000f, 1.0f);      // #76B900
const ImVec4 kColNvGreenHover(0.525f, 0.816f, 0.039f, 1.0f); // #86D00A
const ImVec4 kColNvGreenActive(0.392f, 0.616f, 0.000f, 1.0f);
const ImVec4 kColGreen(0.247f, 0.725f, 0.314f, 1.0f);        // #3FB950
const ImVec4 kColAmber(0.898f, 0.663f, 0.231f, 1.0f);        // #E5A93B
const ImVec4 kColRed(0.898f, 0.282f, 0.302f, 1.0f);          // #E5484D
const ImVec4 kColText(0.925f, 0.941f, 0.961f, 1.0f);         // #ECF0F5
const ImVec4 kColTextMuted(0.580f, 0.631f, 0.702f, 1.0f);    // #94A1B3

template <typename Ptr>
ImTextureID ToImTextureID(Ptr* srv) {
    if constexpr (std::is_pointer_v<ImTextureID>) {
        return reinterpret_cast<ImTextureID>(srv);
    } else {
        return static_cast<ImTextureID>(reinterpret_cast<uintptr_t>(srv));
    }
}

ImVec4 HealthColor(HealthLevel level) {
    switch (level) {
        case HealthLevel::Amber:
            return kColAmber;
        case HealthLevel::Red:
            return kColRed;
        case HealthLevel::Green:
        default:
            return kColGreen;
    }
}

std::string FormatDurationMMSS(double seconds) {
    if (seconds < 0.0) {
        seconds = 0.0;
    }
    const int total = static_cast<int>(std::llround(seconds));
    const int mins = total / 60;
    const int secs = total % 60;
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%02d:%02d", mins, secs);
    return std::string(buf);
}

std::string FormatBytesHuman(uint64_t bytes) {
    constexpr double kKB = 1024.0;
    constexpr double kMB = 1024.0 * 1024.0;
    constexpr double kGB = 1024.0 * 1024.0 * 1024.0;
    char buf[48]{};
    if (bytes >= static_cast<uint64_t>(kGB)) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", static_cast<double>(bytes) / kGB);
    } else if (bytes >= static_cast<uint64_t>(kMB)) {
        std::snprintf(buf, sizeof(buf), "%.1f MB", static_cast<double>(bytes) / kMB);
    } else if (bytes >= static_cast<uint64_t>(kKB)) {
        std::snprintf(buf, sizeof(buf), "%.0f KB", static_cast<double>(bytes) / kKB);
    } else {
        std::snprintf(buf, sizeof(buf), "%llu B", static_cast<unsigned long long>(bytes));
    }
    return std::string(buf);
}

std::string FormatMegabytesHuman(double mb) {
    if (mb < 0.0) {
        mb = 0.0;
    }
    char buf[48]{};
    if (mb >= 1024.0) {
        std::snprintf(buf, sizeof(buf), "%.2f GB", mb / 1024.0);
    } else {
        std::snprintf(buf, sizeof(buf), "%.0f MB", mb);
    }
    return std::string(buf);
}

bool IsModifierKey(uint32_t vk) {
    return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
           vk == VK_LSHIFT || vk == VK_RSHIFT ||
           vk == VK_LCONTROL || vk == VK_RCONTROL ||
           vk == VK_LMENU || vk == VK_RMENU ||
           vk == VK_LWIN || vk == VK_RWIN;
}

std::string VirtualKeyToName(uint32_t vk) {
    if (vk >= VK_F1 && vk <= VK_F24) {
        return "F" + std::to_string(vk - VK_F1 + 1);
    }
    if (vk >= '0' && vk <= '9') {
        return std::string(1, static_cast<char>(vk));
    }
    if (vk >= 'A' && vk <= 'Z') {
        return std::string(1, static_cast<char>(vk));
    }
    switch (vk) {
        case VK_INSERT: return "Insert";
        case VK_DELETE: return "Delete";
        case VK_HOME: return "Home";
        case VK_END: return "End";
        case VK_PRIOR: return "Page Up";
        case VK_NEXT: return "Page Down";
        case VK_PAUSE: return "Pause";
        case VK_SCROLL: return "Scroll Lock";
        case VK_SNAPSHOT: return "Print Screen";
        case VK_SPACE: return "Space";
        case VK_BACK: return "Backspace";
        case VK_TAB: return "Tab";
        case VK_RETURN: return "Enter";
        default: break;
    }

    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (scan != 0) {
        wchar_t key_name[64]{};
        LONG lparam = static_cast<LONG>(scan) << 16;
        if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN ||
            vk == VK_DIVIDE || vk == VK_NUMLOCK) {
            lparam |= (1 << 24);
        }
        if (GetKeyNameTextW(lparam, key_name, 64) > 0) {
            return WideToUtf8(key_name);
        }
    }
    char hex_buf[16]{};
    std::snprintf(hex_buf, sizeof(hex_buf), "Key 0x%02X", static_cast<unsigned>(vk));
    return std::string(hex_buf);
}

std::string FormatHotkeyText(uint32_t vk, uint32_t modifiers) {
    std::string out;
    if (modifiers & MOD_CONTROL) {
        out += "Ctrl + ";
    }
    if (modifiers & MOD_ALT) {
        out += "Alt + ";
    }
    if (modifiers & MOD_SHIFT) {
        out += "Shift + ";
    }
    out += VirtualKeyToName(vk);
    return out;
}

const char* ResolutionPresetLabel(ResolutionPreset preset) {
    switch (preset) {
        case ResolutionPreset::MatchGame: return "Match Game";
        case ResolutionPreset::UHD_4K:    return "4K (3840x2160)";
        case ResolutionPreset::QHD_1440p: return "1440p (2560x1440)";
        case ResolutionPreset::FHD_1080p: return "1080p (1920x1080)";
        case ResolutionPreset::HD_720p:   return "720p (1280x720)";
        default:                          return "Match Game";
    }
}

const char* ShortResolutionLabel(ResolutionPreset preset) {
    switch (preset) {
        case ResolutionPreset::MatchGame: return "Match";
        case ResolutionPreset::UHD_4K:    return "4K";
        case ResolutionPreset::QHD_1440p: return "1440p";
        case ResolutionPreset::FHD_1080p: return "1080p";
        case ResolutionPreset::HD_720p:   return "720p";
        default:                          return "Match";
    }
}

const char* NvencPresetLabel(NvencPreset preset) {
    switch (preset) {
        case NvencPreset::P1: return "P1 - Fastest (Lowest GPU Load)";
        case NvencPreset::P2: return "P2 - Fast";
        case NvencPreset::P3: return "P3 - Balanced (Recommended)";
        case NvencPreset::P4: return "P4 - High Quality";
        case NvencPreset::P5: return "P5 - Best Quality";
        default:              return "P3 - Balanced (Recommended)";
    }
}

std::filesystem::path GetExecutableDir() {
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

int CALLBACK BrowseFolderCallback(HWND hwnd, UINT msg, LPARAM /*lParam*/, LPARAM lpData) {
    if (msg == BFFM_INITIALIZED && lpData != 0) {
        SendMessageW(hwnd, BFFM_SETSELECTIONW, TRUE, lpData);
    }
    return 0;
}

std::string PickFolderDialog(HWND owner, const std::string& current_folder) {
    const std::wstring initial_wide = Utf8ToWide(current_folder);

    Microsoft::WRL::ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(
        CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (SUCCEEDED(hr) && dialog) {
        DWORD options = 0;
        if (SUCCEEDED(dialog->GetOptions(&options))) {
            dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        }
        dialog->SetTitle(L"Choose where NVClip saves your clips");

        if (!initial_wide.empty()) {
            Microsoft::WRL::ComPtr<IShellItem> initial_item;
            if (SUCCEEDED(SHCreateItemFromParsingName(
                    initial_wide.c_str(), nullptr, IID_PPV_ARGS(&initial_item))) &&
                initial_item) {
                dialog->SetFolder(initial_item.Get());
            }
        }

        if (SUCCEEDED(dialog->Show(owner))) {
            Microsoft::WRL::ComPtr<IShellItem> result_item;
            if (SUCCEEDED(dialog->GetResult(&result_item)) && result_item) {
                PWSTR raw_path = nullptr;
                if (SUCCEEDED(result_item->GetDisplayName(SIGDN_FILESYSPATH, &raw_path)) && raw_path) {
                    std::string chosen = WideToUtf8(raw_path);
                    CoTaskMemFree(raw_path);
                    return chosen;
                }
            }
        }
        return {};
    }

    // Fallback to SHBrowseForFolderW if IFileOpenDialog is unavailable
    BROWSEINFOW bi{};
    bi.hwndOwner = owner;
    bi.lpszTitle = L"Choose where NVClip saves your clips";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_USENEWUI;
    bi.lpfn = BrowseFolderCallback;
    bi.lParam = reinterpret_cast<LPARAM>(initial_wide.c_str());

    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) {
        return {};
    }
    wchar_t path_buf[MAX_PATH]{};
    std::string chosen;
    if (SHGetPathFromIDListW(pidl, path_buf)) {
        chosen = WideToUtf8(path_buf);
    }
    CoTaskMemFree(pidl);
    return chosen;
}

void DrawStatusDot(ImDrawList* draw_list, ImVec2 center, float radius, ImVec4 color) {
    draw_list->AddCircleFilled(center, radius, ImGui::GetColorU32(color), 16);
}

void GetMonitorWorkAreaForWindow(HWND target_hwnd, RECT& out_rc) {
    HMONITOR mon = nullptr;
    if (target_hwnd && IsWindow(target_hwnd)) {
        mon = MonitorFromWindow(target_hwnd, MONITOR_DEFAULTTONEAREST);
    } else {
        POINT pt{};
        if (GetCursorPos(&pt)) {
            mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        } else {
            mon = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        }
    }
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (mon && GetMonitorInfoW(mon, &mi)) {
        out_rc = mi.rcWork;
        return;
    }
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &out_rc, 0)) {
        out_rc = RECT{0, 0, 1920, 1080};
    }
}

// --- Crisp Vector Icons via ImDrawList (zero missing Unicode glyphs) ---

void DrawIconPlay(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r = s * 0.44f;
    const ImVec2 p1(c.x - r * 0.68f, c.y - r * 0.92f);
    const ImVec2 p2(c.x + r * 0.95f, c.y);
    const ImVec2 p3(c.x - r * 0.68f, c.y + r * 0.92f);
    dl->AddTriangleFilled(p1, p2, p3, col);
}

void DrawIconPause(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.42f;
    const float w = std::max(2.0f, s * 0.16f);
    const float gap = std::max(1.5f, s * 0.11f);
    dl->AddRectFilled(ImVec2(c.x - gap - w, c.y - h), ImVec2(c.x - gap, c.y + h), col, 1.5f);
    dl->AddRectFilled(ImVec2(c.x + gap, c.y - h), ImVec2(c.x + gap + w, c.y + h), col, 1.5f);
}

void DrawIconStop(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r = s * 0.36f;
    dl->AddRectFilled(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, 2.0f);
}

void DrawIconRestart(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.40f;
    const float bar_w = std::max(2.0f, s * 0.13f);
    const float left_x = c.x - s * 0.36f;
    dl->AddRectFilled(ImVec2(left_x, c.y - h), ImVec2(left_x + bar_w, c.y + h), col, 1.0f);
    const ImVec2 p1(c.x + s * 0.38f, c.y - h);
    const ImVec2 p2(c.x - s * 0.14f, c.y);
    const ImVec2 p3(c.x + s * 0.38f, c.y + h);
    dl->AddTriangleFilled(p1, p2, p3, col);
}

void DrawIconRewind(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.36f;
    const float tw = s * 0.38f;
    dl->AddTriangleFilled(ImVec2(c.x - s * 0.04f, c.y - h), ImVec2(c.x - s * 0.04f - tw, c.y), ImVec2(c.x - s * 0.04f, c.y + h), col);
    dl->AddTriangleFilled(ImVec2(c.x + s * 0.40f, c.y - h), ImVec2(c.x + s * 0.40f - tw, c.y), ImVec2(c.x + s * 0.40f, c.y + h), col);
}

void DrawIconFastForward(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.36f;
    const float tw = s * 0.38f;
    dl->AddTriangleFilled(ImVec2(c.x - s * 0.40f, c.y - h), ImVec2(c.x - s * 0.40f + tw, c.y), ImVec2(c.x - s * 0.40f, c.y + h), col);
    dl->AddTriangleFilled(ImVec2(c.x + s * 0.04f, c.y - h), ImVec2(c.x + s * 0.04f + tw, c.y), ImVec2(c.x + s * 0.04f, c.y + h), col);
}

void DrawIconStepBack(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.38f;
    const float bar_w = std::max(2.0f, s * 0.13f);
    dl->AddRectFilled(ImVec2(c.x + s * 0.22f, c.y - h), ImVec2(c.x + s * 0.22f + bar_w, c.y + h), col, 1.0f);
    dl->AddTriangleFilled(ImVec2(c.x + s * 0.14f, c.y - h), ImVec2(c.x - s * 0.34f, c.y), ImVec2(c.x + s * 0.14f, c.y + h), col);
}

void DrawIconStepForward(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float h = s * 0.38f;
    const float bar_w = std::max(2.0f, s * 0.13f);
    dl->AddTriangleFilled(ImVec2(c.x - s * 0.14f, c.y - h), ImVec2(c.x + s * 0.34f, c.y), ImVec2(c.x - s * 0.14f, c.y + h), col);
    dl->AddRectFilled(ImVec2(c.x - s * 0.35f, c.y - h), ImVec2(c.x - s * 0.35f + bar_w, c.y + h), col, 1.0f);
}

void DrawIconVolume(ImDrawList* dl, ImVec2 c, float s, ImU32 col, bool muted) {
    // Speaker body
    const float bx1 = c.x - s * 0.42f;
    const float bx2 = c.x - s * 0.18f;
    const float by1 = c.y - s * 0.18f;
    const float by2 = c.y + s * 0.18f;
    dl->AddRectFilled(ImVec2(bx1, by1), ImVec2(bx2, by2), col, 1.0f);

    const ImVec2 cone[4] = {
        ImVec2(bx2, by1),
        ImVec2(c.x + s * 0.06f, c.y - s * 0.38f),
        ImVec2(c.x + s * 0.06f, c.y + s * 0.38f),
        ImVec2(bx2, by2)
    };
    dl->AddConvexPolyFilled(cone, 4, col);

    const float stroke = std::max(1.4f, s * 0.10f);
    if (muted) {
        const ImU32 slash_col = ImGui::GetColorU32(kColRed);
        dl->AddLine(
            ImVec2(c.x + s * 0.16f, c.y - s * 0.24f),
            ImVec2(c.x + s * 0.46f, c.y + s * 0.24f),
            slash_col,
            stroke * 1.2f);
        dl->AddLine(
            ImVec2(c.x + s * 0.46f, c.y - s * 0.24f),
            ImVec2(c.x + s * 0.16f, c.y + s * 0.24f),
            slash_col,
            stroke * 1.2f);
    } else {
        dl->PathClear();
        dl->PathArcTo(ImVec2(c.x + s * 0.06f, c.y), s * 0.24f, -0.68f, 0.68f, 10);
        dl->PathStroke(col, 0, stroke);
        dl->PathClear();
        dl->PathArcTo(ImVec2(c.x + s * 0.06f, c.y), s * 0.40f, -0.68f, 0.68f, 12);
        dl->PathStroke(col, 0, stroke);
    }
}

void DrawIconGear(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r_outer = s * 0.34f;
    const float stroke = std::max(1.6f, s * 0.12f);
    dl->AddCircle(c, r_outer * 0.72f, col, 16, stroke);
    for (int i = 0; i < 8; ++i) {
        const float ang = static_cast<float>(i) * (3.14159265f * 0.25f);
        const float cs = std::cos(ang);
        const float sn = std::sin(ang);
        dl->AddLine(
            ImVec2(c.x + cs * (r_outer * 0.68f), c.y + sn * (r_outer * 0.68f)),
            ImVec2(c.x + cs * (r_outer * 1.15f), c.y + sn * (r_outer * 1.15f)),
            col,
            stroke * 1.15f);
    }
}

void DrawIconReplay(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r = s * 0.36f;
    const float stroke = std::max(1.6f, s * 0.12f);
    dl->PathClear();
    dl->PathArcTo(c, r, -2.5f, 2.0f, 16);
    dl->PathStroke(col, 0, stroke);
    // Arrowhead near -2.5 rad (top-left)
    const float ax = c.x + std::cos(-2.5f) * r;
    const float ay = c.y + std::sin(-2.5f) * r;
    dl->AddTriangleFilled(
        ImVec2(ax - s * 0.14f, ay + s * 0.08f),
        ImVec2(ax + s * 0.12f, ay - s * 0.12f),
        ImVec2(ax + s * 0.14f, ay + s * 0.16f),
        col);
}

void DrawIconSave(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float stroke = std::max(1.5f, s * 0.11f);
    // Downward arrow
    dl->AddLine(ImVec2(c.x, c.y - s * 0.38f), ImVec2(c.x, c.y + s * 0.14f), col, stroke);
    dl->AddTriangleFilled(
        ImVec2(c.x - s * 0.24f, c.y - s * 0.02f),
        ImVec2(c.x + s * 0.24f, c.y - s * 0.02f),
        ImVec2(c.x, c.y + s * 0.24f),
        col);
    // Tray bracket
    dl->AddLine(ImVec2(c.x - s * 0.36f, c.y + s * 0.14f), ImVec2(c.x - s * 0.36f, c.y + s * 0.36f), col, stroke);
    dl->AddLine(ImVec2(c.x - s * 0.36f, c.y + s * 0.36f), ImVec2(c.x + s * 0.36f, c.y + s * 0.36f), col, stroke);
    dl->AddLine(ImVec2(c.x + s * 0.36f, c.y + s * 0.36f), ImVec2(c.x + s * 0.36f, c.y + s * 0.14f), col, stroke);
}

void DrawIconFolder(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float w = s * 0.44f;
    const float h = s * 0.34f;
    const float stroke = std::max(1.4f, s * 0.10f);
    // Tab + body
    dl->AddRectFilled(ImVec2(c.x - w, c.y - h), ImVec2(c.x - w * 0.1f, c.y - h * 0.35f), col, 1.5f);
    dl->AddRect(ImVec2(c.x - w, c.y - h * 0.48f), ImVec2(c.x + w, c.y + h), col, 2.0f, 0, stroke);
    dl->AddLine(ImVec2(c.x - w, c.y - h * 0.12f), ImVec2(c.x + w, c.y - h * 0.12f), col, stroke * 0.85f);
}

void DrawIconTrash(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float stroke = std::max(1.4f, s * 0.10f);
    const float w = s * 0.28f;
    // Lid + handle
    dl->AddLine(ImVec2(c.x - w * 1.25f, c.y - s * 0.22f), ImVec2(c.x + w * 1.25f, c.y - s * 0.22f), col, stroke);
    dl->AddRect(ImVec2(c.x - w * 0.45f, c.y - s * 0.38f), ImVec2(c.x + w * 0.45f, c.y - s * 0.22f), col, 1.0f, 0, stroke);
    // Can body
    dl->AddRect(ImVec2(c.x - w, c.y - s * 0.20f), ImVec2(c.x + w, c.y + s * 0.38f), col, 1.5f, 0, stroke);
    dl->AddLine(ImVec2(c.x - w * 0.35f, c.y - s * 0.04f), ImVec2(c.x - w * 0.35f, c.y + s * 0.24f), col, stroke * 0.85f);
    dl->AddLine(ImVec2(c.x + w * 0.35f, c.y - s * 0.04f), ImVec2(c.x + w * 0.35f, c.y + s * 0.24f), col, stroke * 0.85f);
}

void DrawIconClose(ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
    const float r = s * 0.32f;
    const float stroke = std::max(1.6f, s * 0.12f);
    dl->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), col, stroke);
    dl->AddLine(ImVec2(c.x + r, c.y - r), ImVec2(c.x - r, c.y + r), col, stroke);
}

template <typename DrawFn>
bool IconButton(
    const char* id,
    DrawFn&& draw_icon,
    const ImVec2& size,
    const char* tooltip = nullptr,
    ImVec4 icon_color = kColText) {
    const bool clicked = ImGui::Button(id, size);
    const ImVec2 p_min = ImGui::GetItemRectMin();
    const ImVec2 p_max = ImGui::GetItemRectMax();
    const ImVec2 center((p_min.x + p_max.x) * 0.5f, (p_min.y + p_max.y) * 0.5f);
    const float icon_size = std::min(p_max.x - p_min.x, p_max.y - p_min.y) * 0.62f;
    if (ImGui::GetStyle().Alpha < 0.99f) {
        icon_color.w *= ImGui::GetStyle().Alpha;
    }
    draw_icon(ImGui::GetWindowDrawList(), center, icon_size, ImGui::GetColorU32(icon_color));
    if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", tooltip);
    }
    return clicked;
}

template <typename DrawFn>
bool IconTextButton(
    const char* id,
    DrawFn&& draw_icon,
    const char* label,
    const ImVec2& size,
    float dpi_scale,
    const char* tooltip = nullptr,
    ImVec4 content_color = kColText) {
    const bool clicked = ImGui::Button(id, size);
    const ImVec2 p_min = ImGui::GetItemRectMin();
    const ImVec2 p_max = ImGui::GetItemRectMax();
    const float w = p_max.x - p_min.x;
    const float h = p_max.y - p_min.y;
    const float icon_s = std::min(ImGui::GetFontSize() * 0.92f, h * 0.56f);
    const float gap = 6.0f * dpi_scale;
    const ImVec2 text_sz = ImGui::CalcTextSize(label);
    const float total_content_w = icon_s + gap + text_sz.x;
    const float pad_x = 6.0f * dpi_scale;
    const float start_x = std::max(p_min.x + pad_x, p_min.x + (w - total_content_w) * 0.5f);
    const float center_y = (p_min.y + p_max.y) * 0.5f;

    if (ImGui::GetStyle().Alpha < 0.99f) {
        content_color.w *= ImGui::GetStyle().Alpha;
    }
    const ImU32 ucol = ImGui::GetColorU32(content_color);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->PushClipRect(
        ImVec2(p_min.x + 3.0f, p_min.y + 2.0f),
        ImVec2(p_max.x - 3.0f, p_max.y - 2.0f),
        true);
    draw_icon(dl, ImVec2(start_x + icon_s * 0.5f, center_y), icon_s, ucol);
    dl->AddText(ImVec2(start_x + icon_s + gap, center_y - text_sz.y * 0.5f), ucol, label);
    dl->PopClipRect();

    if (tooltip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("%s", tooltip);
    }
    return clicked;
}

void DrawInlineBadgeBanner(
    const char* id,
    ImVec4 accent_color,
    const char* title,
    const std::string& body,
    float dpi_scale) {
    ImGui::PushID(id);
    ImVec4 bg = accent_color;
    bg.w = 0.14f;
    ImVec4 border = accent_color;
    border.w = 0.55f;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, bg);
    ImGui::PushStyleColor(ImGuiCol_Border, border);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f * dpi_scale);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * dpi_scale, 8.0f * dpi_scale));

    ImGui::BeginChild(
        id,
        ImVec2(-1.0f, 0.0f),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

    ImGui::PushStyleColor(ImGuiCol_Text, accent_color);
    ImGui::TextUnformatted(title);
    ImGui::PopStyleColor();
    ImGui::SameLine(0.0f, 8.0f * dpi_scale);
    ImGui::PushStyleColor(ImGuiCol_Text, kColText);
    ImGui::TextWrapped("%s", body.c_str());
    ImGui::PopStyleColor();

    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    ImGui::PopID();
}

LRESULT CALLBACK MpvHostWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
            return 1;
        }
        case WM_LBUTTONDOWN: {
            HWND parent = GetParent(hwnd);
            if (parent) {
                SetFocus(parent);
                PostMessageW(parent, kMsgMpvClicked, 0, 0);
            }
            return 0;
        }
        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

struct MpvApi {
    using PfnCreate = decltype(&::mpv_create);
    using PfnSetOptionString = decltype(&::mpv_set_option_string);
    using PfnInitialize = decltype(&::mpv_initialize);
    using PfnCommand = decltype(&::mpv_command);
    using PfnSetPropertyString = decltype(&::mpv_set_property_string);
    using PfnGetPropertyString = decltype(&::mpv_get_property_string);
    using PfnFree = decltype(&::mpv_free);
    using PfnTerminateDestroy = decltype(&::mpv_terminate_destroy);

    HMODULE dll = nullptr;
    bool load_attempted = false;
    bool loaded = false;
    std::string load_error;

    PfnCreate create = nullptr;
    PfnSetOptionString set_option_string = nullptr;
    PfnInitialize initialize = nullptr;
    PfnCommand command = nullptr;
    PfnSetPropertyString set_property_string = nullptr;
    PfnGetPropertyString get_property_string = nullptr;
    PfnFree free = nullptr;
    PfnTerminateDestroy terminate_destroy = nullptr;

    bool EnsureLoaded() {
        if (loaded) {
            return true;
        }
        if (load_attempted) {
            return false;
        }
        load_attempted = true;

        const std::filesystem::path exe_dir = GetExecutableDir();
        if (!exe_dir.empty()) {
            const std::filesystem::path local_dll = exe_dir / L"libmpv-2.dll";
            dll = LoadLibraryW(local_dll.c_str());
        }
        if (!dll) {
            dll = LoadLibraryA("libmpv-2.dll");
        }
        if (!dll) {
            load_error = "Could not load libmpv-2.dll. Place libmpv-2.dll next to NVClip.exe to play clips inside the app.";
            return false;
        }

        create = reinterpret_cast<PfnCreate>(GetProcAddress(dll, "mpv_create"));
        set_option_string = reinterpret_cast<PfnSetOptionString>(GetProcAddress(dll, "mpv_set_option_string"));
        initialize = reinterpret_cast<PfnInitialize>(GetProcAddress(dll, "mpv_initialize"));
        command = reinterpret_cast<PfnCommand>(GetProcAddress(dll, "mpv_command"));
        set_property_string = reinterpret_cast<PfnSetPropertyString>(GetProcAddress(dll, "mpv_set_property_string"));
        get_property_string = reinterpret_cast<PfnGetPropertyString>(GetProcAddress(dll, "mpv_get_property_string"));
        free = reinterpret_cast<PfnFree>(GetProcAddress(dll, "mpv_free"));
        terminate_destroy = reinterpret_cast<PfnTerminateDestroy>(GetProcAddress(dll, "mpv_terminate_destroy"));

        if (!create || !set_option_string || !initialize || !command ||
            !set_property_string || !get_property_string || !free || !terminate_destroy) {
            FreeLibrary(dll);
            dll = nullptr;
            load_error = "libmpv-2.dll was found, but one or more required video playback functions are missing.";
            return false;
        }

        loaded = true;
        return true;
    }

    void Unload() {
        if (dll) {
            FreeLibrary(dll);
            dll = nullptr;
        }
        create = nullptr;
        set_option_string = nullptr;
        initialize = nullptr;
        command = nullptr;
        set_property_string = nullptr;
        get_property_string = nullptr;
        free = nullptr;
        terminate_destroy = nullptr;
        loaded = false;
    }
};

struct ThumbnailEntry {
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    std::string key;
    uint32_t width = 0;
    uint32_t height = 0;
    bool failed = false;
};

struct MpvRect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
    bool visible = false;

    bool operator==(const MpvRect& other) const {
        return x == other.x && y == other.y && w == other.w && h == other.h && visible == other.visible;
    }
};

} // namespace

struct UiShell::Impl {
    HINSTANCE hinstance = nullptr;
    HWND hwnd = nullptr;
    HWND mpv_hwnd = nullptr;
    bool main_class_registered = false;
    bool mpv_class_registered = false;
    bool imgui_initialized = false;
    bool initialized = false;
    bool shutting_down = false;

    bool tray_icon_added = false;
    bool tray_balloon_shown = false;
    bool allow_real_close = false;
    UINT msg_taskbar_created = 0;

    float dpi_scale = 1.0f;
    float base_font_dpi_scale = 1.0f;

    // Dedicated D3D11 objects for ImGui UI only
    Microsoft::WRL::ComPtr<ID3D11Device> d3d_device;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> d3d_context;
    Microsoft::WRL::ComPtr<IDXGISwapChain> swap_chain;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> main_rtv;

    // WIC + thumbnail cache
    Microsoft::WRL::ComPtr<IWICImagingFactory> wic_factory;
    std::unordered_map<std::string, ThumbnailEntry> thumbnail_cache;

    // Dynamic libmpv state
    MpvApi mpv_api;
    mpv_handle* mpv = nullptr;
    bool player_open = false;
    bool player_paused = false;
    float player_speed = 1.0f;
    float player_volume = 100.0f;
    bool player_muted = false;
    bool player_seeking = false;
    double last_scrub_seek_sec = -1.0;
    double player_pos_sec = 0.0;
    double player_dur_sec = 0.0;
    std::string player_clip_id;
    std::string player_title;
    std::string player_error;
    MpvRect last_mpv_rect;

    // Callbacks and state
    UiCallbacks callbacks;
    std::mutex snapshot_mutex;
    UiSnapshot pending_snapshot;
    bool has_pending_snapshot = false;
    std::vector<SaveResult> pending_save_notifications;

    UiSnapshot snapshot;
    AppConfig working_config;
    bool slider_editing = false;
    bool settings_open = false;

    // Hotkey state
    bool hotkey_registered = false;
    uint32_t registered_vk = 0;
    uint32_t registered_mods = 0;
    bool rebinding_hotkey = false;
    std::string hotkey_error;

    // Delete confirmation
    std::string pending_delete_clip_id;
    std::chrono::steady_clock::time_point pending_delete_deadline{};

    // Toast notification
    std::string toast_message;
    bool toast_is_error = false;
    std::chrono::steady_clock::time_point toast_deadline{};

    // Event-driven dirty tracking
    int frames_to_render = 3;
    UINT pending_resize_w = 0;
    UINT pending_resize_h = 0;

    void MarkDirty(int frames = 2) {
        if (frames > frames_to_render) {
            frames_to_render = frames;
        }
    }

    bool CreateDeviceD3D(HWND target_hwnd) {
        DXGI_SWAP_CHAIN_DESC sd{};
        sd.BufferCount = 2;
        sd.BufferDesc.Width = 0;
        sd.BufferDesc.Height = 0;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferDesc.RefreshRate.Numerator = 60;
        sd.BufferDesc.RefreshRate.Denominator = 1;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = target_hwnd;
        sd.SampleDesc.Count = 1;
        sd.SampleDesc.Quality = 0;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        UINT create_flags = 0;
        const D3D_FEATURE_LEVEL feature_levels[2] = {
            D3D_FEATURE_LEVEL_11_0,
            D3D_FEATURE_LEVEL_10_0
        };
        D3D_FEATURE_LEVEL selected_level = D3D_FEATURE_LEVEL_11_0;

        HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            create_flags,
            feature_levels,
            2,
            D3D11_SDK_VERSION,
            &sd,
            &swap_chain,
            &d3d_device,
            &selected_level,
            &d3d_context);

        if (hr == DXGI_ERROR_UNSUPPORTED) {
            hr = D3D11CreateDeviceAndSwapChain(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                create_flags,
                feature_levels,
                2,
                D3D11_SDK_VERSION,
                &sd,
                &swap_chain,
                &d3d_device,
                &selected_level,
                &d3d_context);
        }
        if (FAILED(hr)) {
            return false;
        }
        CreateRenderTarget();
        return main_rtv != nullptr;
    }

    void CreateRenderTarget() {
        main_rtv.Reset();
        if (!swap_chain || !d3d_device) {
            return;
        }
        Microsoft::WRL::ComPtr<ID3D11Texture2D> back_buffer;
        if (SUCCEEDED(swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))) && back_buffer) {
            d3d_device->CreateRenderTargetView(back_buffer.Get(), nullptr, &main_rtv);
        }
    }

    void CleanupDeviceD3D() {
        main_rtv.Reset();
        swap_chain.Reset();
        d3d_context.Reset();
        d3d_device.Reset();
    }

    void BuildNvTheme(float scale) {
        ImGuiStyle fresh_style;
        ImGui::GetStyle() = fresh_style;
        ImGui::StyleColorsDark();
        ImGuiStyle& style = ImGui::GetStyle();
        style.WindowPadding = ImVec2(14.0f, 12.0f);
        style.FramePadding = ImVec2(10.0f, 6.0f);
        style.CellPadding = ImVec2(8.0f, 5.0f);
        style.ItemSpacing = ImVec2(10.0f, 8.0f);
        style.ItemInnerSpacing = ImVec2(6.0f, 4.0f);
        style.ScrollbarSize = 11.0f;
        style.GrabMinSize = 12.0f;

        style.WindowRounding = 0.0f;
        style.ChildRounding = 8.0f;
        style.FrameRounding = 6.0f;
        style.PopupRounding = 6.0f;
        style.ScrollbarRounding = 6.0f;
        style.GrabRounding = 6.0f;
        style.TabRounding = 6.0f;

        style.WindowBorderSize = 0.0f;
        style.ChildBorderSize = 1.0f;
        style.FrameBorderSize = 1.0f;

        ImVec4* c = style.Colors;
        c[ImGuiCol_Text] = kColText;
        c[ImGuiCol_TextDisabled] = kColTextMuted;
        c[ImGuiCol_WindowBg] = kColBgMain;
        c[ImGuiCol_ChildBg] = kColBgPanel;
        c[ImGuiCol_PopupBg] = kColBgCard;
        c[ImGuiCol_Border] = kColBorder;
        c[ImGuiCol_BorderShadow] = ImVec4(0, 0, 0, 0);

        c[ImGuiCol_FrameBg] = ImVec4(0.145f, 0.165f, 0.196f, 1.0f);
        c[ImGuiCol_FrameBgHovered] = ImVec4(0.190f, 0.215f, 0.255f, 1.0f);
        c[ImGuiCol_FrameBgActive] = ImVec4(0.220f, 0.250f, 0.295f, 1.0f);

        c[ImGuiCol_TitleBg] = kColBgPanel;
        c[ImGuiCol_TitleBgActive] = kColBgCard;

        c[ImGuiCol_CheckMark] = kColNvGreen;
        c[ImGuiCol_SliderGrab] = kColNvGreen;
        c[ImGuiCol_SliderGrabActive] = kColNvGreenHover;

        c[ImGuiCol_Button] = ImVec4(0.165f, 0.188f, 0.224f, 1.0f);
        c[ImGuiCol_ButtonHovered] = ImVec4(0.224f, 0.255f, 0.302f, 1.0f);
        c[ImGuiCol_ButtonActive] = ImVec4(0.137f, 0.157f, 0.188f, 1.0f);

        c[ImGuiCol_Header] = ImVec4(0.463f, 0.725f, 0.000f, 0.28f);
        c[ImGuiCol_HeaderHovered] = ImVec4(0.463f, 0.725f, 0.000f, 0.42f);
        c[ImGuiCol_HeaderActive] = ImVec4(0.463f, 0.725f, 0.000f, 0.55f);

        c[ImGuiCol_Separator] = kColBorder;
        c[ImGuiCol_ScrollbarBg] = ImVec4(0.06f, 0.07f, 0.08f, 0.8f);
        c[ImGuiCol_ScrollbarGrab] = ImVec4(0.24f, 0.27f, 0.32f, 1.0f);
        c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.32f, 0.36f, 0.42f, 1.0f);
        c[ImGuiCol_ScrollbarGrabActive] = kColNvGreen;

        style.ScaleAllSizes(scale);
    }

    bool RegisterSaveHotkey(uint32_t vk, uint32_t modifiers) {
        if (!hwnd) {
            return false;
        }
        if (hotkey_registered) {
            UnregisterHotKey(hwnd, kSaveHotkeyId);
            hotkey_registered = false;
        }
        if (vk == 0) {
            vk = VK_F10;
        }
        const UINT mod_flags = static_cast<UINT>(modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT)) | MOD_NOREPEAT;
        if (RegisterHotKey(hwnd, kSaveHotkeyId, mod_flags, static_cast<UINT>(vk))) {
            hotkey_registered = true;
            registered_vk = vk;
            registered_mods = modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT);
            hotkey_error.clear();
            return true;
        }
        hotkey_error = "Could not register global hotkey (" + FormatHotkeyText(vk, modifiers) +
                       "). Another app may already be using it.";
        return false;
    }

    void UnregisterSaveHotkey() {
        if (hwnd && hotkey_registered) {
            UnregisterHotKey(hwnd, kSaveHotkeyId);
            hotkey_registered = false;
        }
    }

    void AddTrayIcon() {
        if (!hwnd || tray_icon_added) {
            return;
        }
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kMsgTrayIcon;
        nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcsncpy_s(nid.szTip, L"NVClip", _TRUNCATE);
        if (Shell_NotifyIconW(NIM_ADD, &nid)) {
            tray_icon_added = true;
        }
    }

    void RemoveTrayIcon() {
        if (!tray_icon_added || !hwnd) {
            return;
        }
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(NOTIFYICONDATAW);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_icon_added = false;
    }

    void HideToTray() {
        UpdateMpvChildWindow(MpvRect{});
        if (hwnd) {
            ShowWindow(hwnd, SW_HIDE);
        }
        if (!tray_balloon_shown && tray_icon_added && hwnd) {
            NOTIFYICONDATAW nid{};
            nid.cbSize = sizeof(NOTIFYICONDATAW);
            nid.hWnd = hwnd;
            nid.uID = kTrayIconId;
            nid.uFlags = NIF_INFO;
            nid.dwInfoFlags = NIIF_INFO;
            wcsncpy_s(nid.szInfoTitle, L"NVClip", _TRUNCATE);
            wcsncpy_s(
                nid.szInfo,
                L"Still running in the system tray. Double-click the icon to reopen, or right-click to exit.",
                _TRUNCATE);
            Shell_NotifyIconW(NIM_MODIFY, &nid);
            tray_balloon_shown = true;
        }
    }

    void RestoreFromTray() {
        if (!hwnd) {
            return;
        }
        ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(hwnd);
        MarkDirty(3);
    }

    void ShowTrayContextMenu() {
        if (!hwnd) {
            return;
        }
        HMENU menu = CreatePopupMenu();
        if (!menu) {
            return;
        }

        AppendMenuW(menu, MF_STRING, kMenuOpenId, L"Open NVClip");
        SetMenuDefaultItem(menu, static_cast<UINT>(kMenuOpenId), FALSE);

        const std::wstring save_label = Utf8ToWide(
            "Save Replay (" +
            FormatHotkeyText(working_config.hotkey_vk, working_config.hotkey_modifiers) +
            ")");
        UINT save_flags = MF_STRING;
        if (!snapshot.hardware.hardware_eligible) {
            save_flags |= MF_GRAYED;
        }
        AppendMenuW(menu, save_flags, kMenuSaveReplayId, save_label.c_str());

        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kMenuExitId, L"Exit NVClip");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        const UINT cmd = TrackPopupMenu(
            menu,
            TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
            pt.x,
            pt.y,
            0,
            hwnd,
            nullptr);
        DestroyMenu(menu);
        PostMessageW(hwnd, WM_NULL, 0, 0);

        if (cmd == kMenuOpenId) {
            RestoreFromTray();
        } else if (cmd == kMenuSaveReplayId) {
            if (snapshot.hardware.hardware_eligible && callbacks.on_save_instant_replay) {
                callbacks.on_save_instant_replay();
            }
        } else if (cmd == kMenuExitId) {
            allow_real_close = true;
            DestroyWindow(hwnd);
        }
    }

    void EnsureWicFactory() {
        if (!wic_factory) {
            CoCreateInstance(
                CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_factory));
        }
    }

    void PruneThumbnailCache(const std::vector<ClipMeta>& clips) {
        std::unordered_map<std::string, std::string> active_keys;
        active_keys.reserve(clips.size());
        for (const auto& c : clips) {
            const std::string key = c.thumbnail_path + "|" + std::to_string(c.created_unix_time);
            active_keys[c.id] = key;
        }
        for (auto it = thumbnail_cache.begin(); it != thumbnail_cache.end();) {
            auto found = active_keys.find(it->first);
            if (found == active_keys.end() || found->second != it->second.key) {
                it = thumbnail_cache.erase(it);
            } else {
                ++it;
            }
        }
    }

    ID3D11ShaderResourceView* GetOrLoadThumbnail(const ClipMeta& clip, uint32_t& out_w, uint32_t& out_h) {
        if (clip.thumbnail_path.empty()) {
            return nullptr;
        }
        const std::string expected_key = clip.thumbnail_path + "|" + std::to_string(clip.created_unix_time);
        auto it = thumbnail_cache.find(clip.id);
        if (it != thumbnail_cache.end()) {
            if (it->second.key == expected_key) {
                if (it->second.failed) {
                    return nullptr;
                }
                out_w = it->second.width;
                out_h = it->second.height;
                return it->second.srv.Get();
            }
            thumbnail_cache.erase(it);
        }

        ThumbnailEntry entry;
        entry.key = expected_key;

        const std::wstring wide_path = Utf8ToWide(clip.thumbnail_path);
        const DWORD attrs = GetFileAttributesW(wide_path.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        EnsureWicFactory();
        if (!wic_factory || !d3d_device) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        HRESULT hr = wic_factory->CreateDecoderFromFilename(
            wide_path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder);
        if (FAILED(hr) || !decoder) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        hr = decoder->GetFrame(0, &frame);
        if (FAILED(hr) || !frame) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        UINT w = 0;
        UINT h = 0;
        hr = frame->GetSize(&w, &h);
        if (FAILED(hr) || w == 0 || h == 0 || w > 4096 || h > 4096) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        hr = wic_factory->CreateFormatConverter(&converter);
        if (FAILED(hr) || !converter) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        hr = converter->Initialize(
            frame.Get(),
            GUID_WICPixelFormat32bppRGBA,
            WICBitmapDitherTypeNone,
            nullptr,
            0.0,
            WICBitmapPaletteTypeCustom);
        if (FAILED(hr)) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        std::vector<uint8_t> pixels(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u);
        hr = converter->CopyPixels(
            nullptr, w * 4u, static_cast<UINT>(pixels.size()), pixels.data());
        if (FAILED(hr)) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        D3D11_TEXTURE2D_DESC tex_desc{};
        tex_desc.Width = w;
        tex_desc.Height = h;
        tex_desc.MipLevels = 1;
        tex_desc.ArraySize = 1;
        tex_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        tex_desc.SampleDesc.Count = 1;
        tex_desc.Usage = D3D11_USAGE_IMMUTABLE;
        tex_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init_data{};
        init_data.pSysMem = pixels.data();
        init_data.SysMemPitch = w * 4u;

        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        hr = d3d_device->CreateTexture2D(&tex_desc, &init_data, &texture);
        if (FAILED(hr) || !texture) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        D3D11_SHADER_RESOURCE_VIEW_DESC srv_desc{};
        srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srv_desc.Texture2D.MipLevels = 1;

        hr = d3d_device->CreateShaderResourceView(texture.Get(), &srv_desc, &entry.srv);
        if (FAILED(hr) || !entry.srv) {
            entry.failed = true;
            thumbnail_cache.emplace(clip.id, std::move(entry));
            return nullptr;
        }

        entry.width = w;
        entry.height = h;
        ID3D11ShaderResourceView* result = entry.srv.Get();
        out_w = w;
        out_h = h;
        thumbnail_cache.emplace(clip.id, std::move(entry));
        return result;
    }

    void UpdateMpvChildWindow(const MpvRect& target) {
        if (!mpv_hwnd) {
            return;
        }
        if (target == last_mpv_rect) {
            return;
        }
        if (target.visible && target.w > 16 && target.h > 16) {
            SetWindowPos(
                mpv_hwnd,
                nullptr,
                target.x,
                target.y,
                target.w,
                target.h,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            if (!last_mpv_rect.visible) {
                ShowWindow(mpv_hwnd, SW_SHOWNA);
            }
        } else {
            ShowWindow(mpv_hwnd, SW_HIDE);
        }
        last_mpv_rect = target;
    }

    bool EnsureMpvInitialized() {
        if (mpv) {
            return true;
        }
        if (!mpv_api.EnsureLoaded()) {
            player_error = mpv_api.load_error;
            return false;
        }
        if (!mpv_hwnd) {
            player_error = "Video playback window could not be created.";
            return false;
        }

        mpv = mpv_api.create();
        if (!mpv) {
            player_error = "Failed to create libmpv player instance.";
            return false;
        }

        const std::string wid_str = std::to_string(reinterpret_cast<intptr_t>(mpv_hwnd));
        mpv_api.set_option_string(mpv, "wid", wid_str.c_str());
        mpv_api.set_option_string(mpv, "hwdec", "auto-safe");
        mpv_api.set_option_string(mpv, "keep-open", "yes");
        mpv_api.set_option_string(mpv, "osc", "no");
        mpv_api.set_option_string(mpv, "input-default-bindings", "no");
        mpv_api.set_option_string(mpv, "input-vo-keyboard", "no");
        mpv_api.set_option_string(mpv, "terminal", "no");
        mpv_api.set_option_string(mpv, "msg-level", "all=no");
        mpv_api.set_option_string(mpv, "audio-pitch-correction", "no");
        mpv_api.set_option_string(mpv, "audio-buffer", "0.2");

        if (mpv_api.initialize(mpv) < 0) {
            mpv_api.terminate_destroy(mpv);
            mpv = nullptr;
            player_error = "Failed to initialize libmpv video decoder.";
            return false;
        }
        player_error.clear();
        return true;
    }

    void OpenClipInPlayer(const ClipMeta& clip) {
        player_open = true;
        settings_open = false;
        player_clip_id = clip.id;
        player_title = (clip.game_name.empty() ? std::string("Desktop") : clip.game_name) +
                       "  (" + FormatDurationMMSS(clip.duration_seconds) + ")";
        player_paused = false;
        player_speed = 1.0f;
        player_seeking = false;
        last_scrub_seek_sec = -1.0;
        player_pos_sec = 0.0;
        player_dur_sec = clip.duration_seconds;
        player_error.clear();

        if (!EnsureMpvInitialized()) {
            UpdateMpvChildWindow(MpvRect{});
            MarkDirty(3);
            return;
        }

        mpv_api.set_property_string(mpv, "audio-pitch-correction", "no");
        mpv_api.set_property_string(mpv, "speed", "1.0");
        mpv_api.set_property_string(mpv, "pause", "no");
        SetPlayerVolume(player_volume);
        SetPlayerMuted(player_muted);

        const char* cmd[] = {"loadfile", clip.file_path.c_str(), "replace", nullptr};
        if (mpv_api.command(mpv, cmd) < 0) {
            player_error = "Could not open video file for playback.";
        }
        MarkDirty(3);
    }

    void ClosePlayer() {
        player_open = false;
        player_seeking = false;
        last_scrub_seek_sec = -1.0;
        player_clip_id.clear();
        player_title.clear();
        player_error.clear();
        player_paused = false;
        player_pos_sec = 0.0;
        player_dur_sec = 0.0;

        if (mpv && mpv_api.loaded) {
            const char* cmd[] = {"stop", nullptr};
            mpv_api.command(mpv, cmd);
        }
        UpdateMpvChildWindow(MpvRect{});
        MarkDirty(3);
    }

    void SyncMpvStatus() {
        if (!player_open || !mpv || !mpv_api.loaded) {
            return;
        }
        if (char* p = mpv_api.get_property_string(mpv, "pause")) {
            player_paused = (std::string(p) == "yes");
            mpv_api.free(p);
        }
        if (!player_seeking) {
            if (char* pos = mpv_api.get_property_string(mpv, "time-pos")) {
                try {
                    player_pos_sec = std::stod(pos);
                } catch (...) {
                }
                mpv_api.free(pos);
            }
        }
        if (char* dur = mpv_api.get_property_string(mpv, "duration")) {
            try {
                const double d = std::stod(dur);
                if (d > 0.0) {
                    player_dur_sec = d;
                }
            } catch (...) {
            }
            mpv_api.free(dur);
        }
    }

    void SeekPlayerAbsolute(double seconds) {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        const double max_dur = std::max(0.0, player_dur_sec);
        const double clamped = std::clamp(seconds, 0.0, max_dur > 0.0 ? max_dur : seconds);
        char sec_buf[32]{};
        std::snprintf(sec_buf, sizeof(sec_buf), "%.3f", clamped);
        const char* cmd[] = {"seek", sec_buf, "absolute", nullptr};
        mpv_api.command(mpv, cmd);
        player_pos_sec = clamped;
        last_scrub_seek_sec = clamped;
        MarkDirty(2);
    }

    void SeekPlayerRelative(double delta_seconds) {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        if (player_dur_sec > 0.0) {
            SeekPlayerAbsolute(player_pos_sec + delta_seconds);
        } else {
            char delta_buf[32]{};
            std::snprintf(delta_buf, sizeof(delta_buf), "%.3f", delta_seconds);
            const char* cmd[] = {"seek", delta_buf, "relative", nullptr};
            mpv_api.command(mpv, cmd);
            SyncMpvStatus();
            MarkDirty(2);
        }
    }

    void StopAndRewindPlayer() {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        SetPlayerPaused(true);
        SeekPlayerAbsolute(0.0);
    }

    void SetPlayerVolume(float vol) {
        player_volume = std::clamp(vol, 0.0f, 100.0f);
        if (mpv && mpv_api.loaded) {
            const std::string vol_str = std::to_string(static_cast<int>(std::lround(player_volume)));
            mpv_api.set_property_string(mpv, "volume", vol_str.c_str());
        }
        MarkDirty(2);
    }

    void SetPlayerMuted(bool muted) {
        player_muted = muted;
        if (mpv && mpv_api.loaded) {
            mpv_api.set_property_string(mpv, "mute", muted ? "yes" : "no");
        }
        MarkDirty(2);
    }

    void SetPlayerPaused(bool pause) {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        if (!pause && player_dur_sec > 0.5 && player_pos_sec >= player_dur_sec - 0.15) {
            SeekPlayerAbsolute(0.0);
        }
        mpv_api.set_property_string(mpv, "pause", pause ? "yes" : "no");
        player_paused = pause;
        MarkDirty(2);
    }

    void SetPlayerSpeed(float speed, const char* speed_str) {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        mpv_api.set_property_string(mpv, "audio-pitch-correction", "no");
        mpv_api.set_property_string(mpv, "speed", speed_str);
        player_speed = speed;
        MarkDirty(2);
    }

    void StepPlayerFrame(bool forward) {
        if (!mpv || !mpv_api.loaded) {
            return;
        }
        const char* cmd[] = {forward ? "frame-step" : "frame-back-step", nullptr};
        mpv_api.command(mpv, cmd);
        player_paused = true;
        SyncMpvStatus();
        MarkDirty(2);
    }

    void ApplyBitrateGuesstimate(bool apply_ram_cap) {
        const uint64_t safe_mb = snapshot.guardrails.safe_ram_budget_mb > 0
            ? snapshot.guardrails.safe_ram_budget_mb
            : snapshot.hardware.safe_replay_ram_mb;
        working_config.bitrate_mbps = HardwareGuardrails::RecommendedBitrateMbps(
            working_config.resolution,
            working_config.fps,
            working_config.replay_minutes,
            apply_ram_cap ? safe_mb : 0);
    }

    void CommitConfigChange() {
        if (callbacks.on_config_changed) {
            callbacks.on_config_changed(working_config);
        }
        toast_message = "Settings applied & refreshed";
        toast_is_error = false;
        toast_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        MarkDirty(4);
    }

    void ProcessPendingUpdates() {
        bool got_snapshot = false;
        UiSnapshot next_snapshot;
        std::vector<SaveResult> saved_list;

        {
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            if (has_pending_snapshot) {
                next_snapshot = std::move(pending_snapshot);
                has_pending_snapshot = false;
                got_snapshot = true;
            }
            if (!pending_save_notifications.empty()) {
                saved_list = std::move(pending_save_notifications);
                pending_save_notifications.clear();
            }
        }

        if (got_snapshot) {
            snapshot = std::move(next_snapshot);
            if (!slider_editing) {
                working_config = snapshot.config;
            }
            if (!rebinding_hotkey &&
                (snapshot.config.hotkey_vk != registered_vk ||
                 snapshot.config.hotkey_modifiers != registered_mods)) {
                RegisterSaveHotkey(snapshot.config.hotkey_vk, snapshot.config.hotkey_modifiers);
            }
            PruneThumbnailCache(snapshot.clips);
            MarkDirty(2);
        }

        for (const auto& res : saved_list) {
            if (res.ok) {
                const std::string name = res.meta.game_name.empty() ? "Clip" : res.meta.game_name;
                toast_message = "Saved " + name + " clip (" + FormatDurationMMSS(res.meta.duration_seconds) + ")";
                toast_is_error = false;
            } else {
                toast_message = res.error.empty() ? "Could not save clip." : res.error;
                toast_is_error = true;
            }
            toast_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            MarkDirty(2);
        }
    }

    void DrawTopBar() {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpi_scale, 10.0f * dpi_scale));

        ImGui::BeginChild(
            "TopBar",
            ImVec2(-1.0f, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float dot_r = 5.5f * dpi_scale;
        const float line_h = ImGui::GetTextLineHeight();

        // Left: Connection status
        {
            const bool connected = snapshot.foreground_game.connected;
            const bool desktop_capture_active =
                !connected &&
                working_config.allow_desktop_capture &&
                snapshot.foreground_game.capture_mode == CaptureMode::MonitorFallback;
            const ImVec2 p = ImGui::GetCursorScreenPos();
            DrawStatusDot(
                dl,
                ImVec2(p.x + dot_r, p.y + line_h * 0.5f),
                dot_r,
                connected ? kColNvGreen : (desktop_capture_active ? kColAmber : kColTextMuted));
            ImGui::Dummy(ImVec2(dot_r * 2.2f, line_h));
            ImGui::SameLine(0.0f, 6.0f * dpi_scale);

            if (connected) {
                const std::string exe = snapshot.foreground_game.exe_name.empty()
                    ? "Game"
                    : snapshot.foreground_game.exe_name;
                ImGui::Text("Connected: %s", exe.c_str());
                if (snapshot.foreground_game.capture_mode == CaptureMode::MonitorFallback) {
                    const float fallback_w = ImGui::CalcTextSize("(Screen Fallback)").x + 12.0f * dpi_scale;
                    if (ImGui::GetContentRegionAvail().x >= fallback_w) {
                        ImGui::SameLine();
                    }
                    ImGui::TextColored(kColAmber, "(Screen Fallback)");
                }
            } else if (desktop_capture_active) {
                ImGui::TextColored(kColAmber, "Desktop Capture (Enabled)");
            } else {
                ImGui::TextColored(kColTextMuted, "Waiting for game...");
            }
        }

        // Middle: Recording / Buffer status (wraps cleanly if line is narrow)
        {
            ImVec4 state_col = kColTextMuted;
            std::string state_text = "Ready";

            switch (snapshot.recording_state) {
                case RecordingState::ReplayActive:
                    state_col = kColNvGreen;
                    if (!snapshot.foreground_game.connected && !working_config.allow_desktop_capture) {
                        state_text = "Instant Replay Armed (Waiting for game)";
                    } else {
                        state_text = "Instant Replay On  (" +
                                     FormatDurationMMSS(snapshot.buffered_duration_seconds) +
                                     " / " + FormatBytesHuman(snapshot.buffered_bytes) + " in RAM)";
                    }
                    break;
                case RecordingState::ManualRecording:
                    state_col = kColRed;
                    state_text = "Recording Now";
                    break;
                case RecordingState::Blocked:
                    state_col = kColRed;
                    state_text = "Hardware Unsupported";
                    break;
                case RecordingState::Idle:
                default:
                    state_col = kColTextMuted;
                    state_text = "Ready";
                    break;
            }

            const float mid_needed = dot_r * 2.5f + ImGui::CalcTextSize(state_text.c_str()).x + 28.0f * dpi_scale;
            if (ImGui::GetContentRegionAvail().x >= mid_needed) {
                ImGui::SameLine(0.0f, 20.0f * dpi_scale);
            }

            const ImVec2 p = ImGui::GetCursorScreenPos();
            DrawStatusDot(dl, ImVec2(p.x + dot_r, p.y + line_h * 0.5f), dot_r, state_col);
            ImGui::Dummy(ImVec2(dot_r * 2.2f, line_h));
            ImGui::SameLine(0.0f, 6.0f * dpi_scale);
            ImGui::TextColored(state_col, "%s", state_text.c_str());
        }

        // Right: Active Settings badge + Live FPS + Overall Health summary (wraps cleanly)
        {
            char cfg_badge[96]{};
            std::snprintf(
                cfg_badge,
                sizeof(cfg_badge),
                "%s | %d FPS | %d Mbps | %dm",
                ShortResolutionLabel(working_config.resolution),
                working_config.fps,
                working_config.bitrate_mbps,
                working_config.replay_minutes);

            const float cfg_badge_w = ImGui::CalcTextSize(cfg_badge).x + 18.0f * dpi_scale;
            if (ImGui::GetContentRegionAvail().x >= cfg_badge_w + 16.0f * dpi_scale) {
                ImGui::SameLine(0.0f, 16.0f * dpi_scale);
            }
            ImGui::PushStyleColor(ImGuiCol_Button, kColBgCard);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColBgCard);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColBgCard);
            ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
            ImGui::SmallButton(cfg_badge);
            ImGui::PopStyleColor(4);

            if (snapshot.telemetry.is_capturing) {
                char live_fps_buf[48]{};
                std::snprintf(
                    live_fps_buf,
                    sizeof(live_fps_buf),
                    "Live: %.0f FPS",
                    snapshot.telemetry.current_fps);
                const float live_w = ImGui::CalcTextSize(live_fps_buf).x + 14.0f * dpi_scale;
                if (ImGui::GetContentRegionAvail().x >= live_w) {
                    ImGui::SameLine(0.0f, 8.0f * dpi_scale);
                }
                const bool fps_healthy =
                    snapshot.telemetry.current_fps >= static_cast<double>(working_config.fps) * 0.85;
                ImGui::TextColored(fps_healthy ? kColNvGreen : kColAmber, "%s", live_fps_buf);
            }

            HealthLevel level = snapshot.guardrails.level;
            if (snapshot.alert.active &&
                static_cast<int>(snapshot.alert.severity) > static_cast<int>(level)) {
                level = snapshot.alert.severity;
            }
            if (!snapshot.hardware.hardware_eligible) {
                level = HealthLevel::Red;
            }

            std::string summary = snapshot.guardrails.summary;
            if (summary.empty()) {
                summary = snapshot.hardware.hardware_eligible ? "All systems healthy" : "Graphics card check failed";
            }

            const float text_w = ImGui::CalcTextSize(summary.c_str()).x;
            const float needed = text_w + dot_r * 2.5f + 24.0f * dpi_scale;
            if (ImGui::GetContentRegionAvail().x >= needed) {
                ImGui::SameLine(0.0f, 20.0f * dpi_scale);
                const float avail = ImGui::GetContentRegionAvail().x;
                if (avail >= needed - 12.0f * dpi_scale) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - (needed - 14.0f * dpi_scale));
                }
            }

            const ImVec2 p = ImGui::GetCursorScreenPos();
            const ImVec4 hcol = HealthColor(level);
            DrawStatusDot(dl, ImVec2(p.x + dot_r, p.y + line_h * 0.5f), dot_r, hcol);
            ImGui::Dummy(ImVec2(dot_r * 2.2f, line_h));
            ImGui::SameLine(0.0f, 6.0f * dpi_scale);
            ImGui::TextWrapped("%s", summary.c_str());
        }

        // Toast line inside top bar if active
        if (!toast_message.empty() && std::chrono::steady_clock::now() < toast_deadline) {
            ImGui::Spacing();
            ImGui::TextColored(toast_is_error ? kColRed : kColNvGreen, "%s", toast_message.c_str());
        } else if (!toast_message.empty()) {
            toast_message.clear();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void DrawBanners() {
        if (!snapshot.hardware.hardware_eligible) {
            const std::string reason = snapshot.hardware.blocking_reason.empty()
                ? "NVClip requires an NVIDIA RTX 40 or 50 series GPU with driver 570.0 or newer for AV1 recording."
                : snapshot.hardware.blocking_reason;
            DrawInlineBadgeBanner("BannerBlocked", kColRed, "Recording Disabled:", reason, dpi_scale);
        }

        if (snapshot.hardware.hdr_active) {
            const std::string hdr_msg = snapshot.hardware.hdr_warning.empty()
                ? "Windows HDR is on. Recorded clips use standard color (SDR) and may look washed out."
                : snapshot.hardware.hdr_warning;
            DrawInlineBadgeBanner("BannerHdr", kColAmber, "HDR Active:", hdr_msg, dpi_scale);
        }

        if (snapshot.alert.active) {
            std::string body = snapshot.alert.message;
            if (!snapshot.alert.fix_tip.empty()) {
                body += " Tip: " + snapshot.alert.fix_tip;
            }
            DrawInlineBadgeBanner(
                "BannerAlert",
                HealthColor(snapshot.alert.severity),
                "Performance Warning:",
                body,
                dpi_scale);
        }

        if (snapshot.foreground_game.connected && snapshot.foreground_game.is_elevated) {
            DrawInlineBadgeBanner(
                "BannerElevated",
                kColAmber,
                "Admin Game Notice:",
                "This game is running as Administrator, so Windows may block your save hotkey (" +
                    FormatHotkeyText(working_config.hotkey_vk, working_config.hotkey_modifiers) +
                    ") while in-game.",
                dpi_scale);
        }

        if (snapshot.audio_mode == AudioCaptureMode::SystemLoopbackFallback &&
            !snapshot.audio_fallback_notice.empty()) {
            DrawInlineBadgeBanner(
                "BannerAudioFallback",
                kColAmber,
                "Audio Mode:",
                snapshot.audio_fallback_notice,
                dpi_scale);
        }

        if (snapshot.foreground_game.capture_mode == CaptureMode::MonitorFallback) {
            DrawInlineBadgeBanner(
                "BannerMonitorFallback",
                kColAmber,
                "Screen Capture Fallback:",
                "Direct game window capture delivered no frames, so NVClip switched to full-screen capture.",
                dpi_scale);
        }

        if (!hotkey_error.empty()) {
            DrawInlineBadgeBanner("BannerHotkeyErr", kColAmber, "Hotkey Notice:", hotkey_error, dpi_scale);
        }

        if (!snapshot.status_notice.empty()) {
            DrawInlineBadgeBanner("BannerStatus", kColNvGreen, "Info:", snapshot.status_notice, dpi_scale);
        }
    }

    void DrawViewerPlaceholder(float viewer_height) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * dpi_scale, 16.0f * dpi_scale));

        ImGui::BeginChild(
            "ViewerPlaceholderPane",
            ImVec2(0.0f, viewer_height),
            ImGuiChildFlags_Borders,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float emblem_r = 28.0f * dpi_scale;
        const char* title = "Video Viewer";
        const char* subtitle = "Click any saved clip on the right to play it here.";
        const ImVec2 title_sz = ImGui::CalcTextSize(title);
        const ImVec2 sub_sz = ImGui::CalcTextSize(subtitle);

        const float block_h = emblem_r * 2.0f + title_sz.y + sub_sz.y + 24.0f * dpi_scale;
        const float start_y = std::max(0.0f, (avail.y - block_h) * 0.5f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + start_y);

        // Centered circular Play emblem
        {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const ImVec2 center(p.x + avail.x * 0.5f, p.y + emblem_r);
            ImDrawList* dl = ImGui::GetWindowDrawList();
            dl->AddCircleFilled(center, emblem_r, ImGui::GetColorU32(ImVec4(0.463f, 0.725f, 0.0f, 0.14f)), 32);
            dl->AddCircle(center, emblem_r, ImGui::GetColorU32(ImVec4(0.463f, 0.725f, 0.0f, 0.55f)), 32, 1.5f * dpi_scale);
            DrawIconPlay(dl, ImVec2(center.x + 2.0f * dpi_scale, center.y), emblem_r * 0.95f, ImGui::GetColorU32(kColNvGreen));
            ImGui::Dummy(ImVec2(avail.x, emblem_r * 2.0f + 8.0f * dpi_scale));
        }

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - title_sz.x) * 0.5f));
        ImGui::TextColored(kColText, "%s", title);

        ImGui::Spacing();
        if (sub_sz.x <= avail.x) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail.x - sub_sz.x) * 0.5f);
            ImGui::TextColored(kColTextMuted, "%s", subtitle);
        } else {
            ImGui::TextWrapped("%s", subtitle);
        }

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    float ComputeCompactCaptureBarHeight(float left_w) const {
        const float pad_y = 10.0f * dpi_scale;
        const float spacing_y = ImGui::GetStyle().ItemSpacing.y;
        const float btn_h = std::max(34.0f * dpi_scale, ImGui::GetFrameHeight() * 1.25f);
        const float inner_w = std::max(120.0f, left_w - 28.0f * dpi_scale);

        // Check whether Row 2 ("Allow desktop recording" + "Settings") fits on 1 line or wraps to 2
        const float cb_w = ImGui::GetFrameHeight() + ImGui::CalcTextSize("Allow desktop recording").x + 12.0f * dpi_scale;
        const float settings_w = 118.0f * dpi_scale;
        const bool row2_wraps = (cb_w + settings_w + 16.0f * dpi_scale > inner_w);
        const float row2_btn_h = std::max(30.0f * dpi_scale, ImGui::GetFrameHeight() * 1.1f);
        const float row2_h = row2_wraps ? (ImGui::GetFrameHeight() + spacing_y + row2_btn_h) : row2_btn_h;

        return pad_y * 2.0f + btn_h + spacing_y * 2.0f + row2_h + 6.0f * dpi_scale;
    }

    void DrawCompactCaptureBar(float bar_height) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpi_scale, 10.0f * dpi_scale));

        ImGui::BeginChild(
            "CompactCaptureBar",
            ImVec2(0.0f, bar_height),
            ImGuiChildFlags_Borders,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        const bool hw_ok = snapshot.hardware.hardware_eligible;
        const bool is_manual_rec = (snapshot.recording_state == RecordingState::ManualRecording);
        const bool replay_on = working_config.instant_replay_enabled;

        const float avail_w = ImGui::GetContentRegionAvail().x;
        const float spacing_x = ImGui::GetStyle().ItemSpacing.x;
        const float btn_h = std::max(34.0f * dpi_scale, ImGui::GetFrameHeight() * 1.25f);
        const float btn_w = std::max(72.0f * dpi_scale, (avail_w - spacing_x * 2.0f) / 3.0f);

        // Row 1: Primary capture buttons with crisp vector icons
        ImGui::BeginDisabled(!hw_ok);
        {
            // Instant Replay toggle
            const ImVec4 dark_fg(0.05f, 0.06f, 0.07f, 1.0f);
            if (replay_on) {
                ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColNvGreenActive);
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, kColBgCard);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18f, 0.21f, 0.25f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColBgMain);
            }
            const char* replay_label = replay_on ? "Replay: ON" : "Replay: OFF";
            if (IconTextButton(
                    "##BtnInstantReplay",
                    DrawIconReplay,
                    replay_label,
                    ImVec2(btn_w, btn_h),
                    dpi_scale,
                    replay_on ? "Turn Instant Replay off" : "Turn Instant Replay on",
                    replay_on ? dark_fg : kColText)) {
                if (callbacks.on_toggle_instant_replay) {
                    callbacks.on_toggle_instant_replay(!replay_on);
                }
            }
            ImGui::PopStyleColor(3);

            ImGui::SameLine();

            // Save Replay button (fits hotkey cleanly at any width)
            ImGui::BeginDisabled(!replay_on);
            const std::string full_hk = FormatHotkeyText(working_config.hotkey_vk, working_config.hotkey_modifiers);
            const std::string short_hk = VirtualKeyToName(working_config.hotkey_vk);
            std::string save_btn_label = "Save (" + full_hk + ")";
            const float max_save_text_w = btn_w - ImGui::GetFontSize() - 20.0f * dpi_scale;
            if (ImGui::CalcTextSize(save_btn_label.c_str()).x > max_save_text_w) {
                save_btn_label = "Save (" + short_hk + ")";
                if (ImGui::CalcTextSize(save_btn_label.c_str()).x > max_save_text_w) {
                    save_btn_label = "Save";
                }
            }
            const std::string save_tooltip = "Save Instant Replay (" + full_hk + ")";
            if (IconTextButton(
                    "##BtnSaveReplay",
                    DrawIconSave,
                    save_btn_label.c_str(),
                    ImVec2(btn_w, btn_h),
                    dpi_scale,
                    save_tooltip.c_str(),
                    kColText)) {
                if (callbacks.on_save_instant_replay) {
                    callbacks.on_save_instant_replay();
                }
            }
            ImGui::EndDisabled();

            ImGui::SameLine();

            // Manual Record button with crisp red dot indicator
            if (is_manual_rec) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.14f, 0.16f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.18f, 0.20f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.45f, 0.10f, 0.12f, 1.0f));
            } else {
                ImGui::PushStyleColor(ImGuiCol_Button, kColBgCard);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.18f, 0.21f, 0.25f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColBgMain);
            }
            auto draw_rec_dot = [is_manual_rec](ImDrawList* dl, ImVec2 c, float s, ImU32 /*col*/) {
                dl->AddCircleFilled(c, s * 0.38f, ImGui::GetColorU32(is_manual_rec ? kColText : kColRed), 16);
            };
            const char* rec_label = is_manual_rec ? "Stop" : "Record";
            if (IconTextButton(
                    "##BtnManualRec",
                    draw_rec_dot,
                    rec_label,
                    ImVec2(btn_w, btn_h),
                    dpi_scale,
                    is_manual_rec ? "Stop manual recording" : "Start manual recording",
                    kColText)) {
                if (callbacks.on_toggle_manual_record) {
                    callbacks.on_toggle_manual_record();
                }
            }
            ImGui::PopStyleColor(3);
        }
        ImGui::EndDisabled();

        // Row 2: Allow desktop recording checkbox + right-aligned Gear Settings button
        ImGui::Spacing();
        if (ImGui::Checkbox("Allow desktop recording", &working_config.allow_desktop_capture)) {
            CommitConfigChange();
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Off by default so your desktop is never recorded by accident. Check this box only if you want to record your Windows desktop or full screen.");
        }

        const float settings_btn_w = 118.0f * dpi_scale;
        const float settings_btn_h = std::max(30.0f * dpi_scale, ImGui::GetFrameHeight() * 1.1f);
        const float row_avail_after_cb = avail_w - (ImGui::GetItemRectSize().x + spacing_x);
        if (row_avail_after_cb >= settings_btn_w) {
            ImGui::SameLine();
            const float cur_avail = ImGui::GetContentRegionAvail().x;
            if (cur_avail > settings_btn_w) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + cur_avail - settings_btn_w);
            }
        }
        ImGui::PushStyleColor(ImGuiCol_Button, kColBgCard);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.28f, 0.34f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Border, kColNvGreen);
        if (IconTextButton(
                "##BtnSettings",
                DrawIconGear,
                "Settings",
                ImVec2(settings_btn_w, settings_btn_h),
                dpi_scale,
                "Open quality, audio, folder, and hotkey settings",
                kColText)) {
            settings_open = true;
            MarkDirty(2);
        }
        ImGui::PopStyleColor(3);

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void DrawSettingsPanel() {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * dpi_scale, 14.0f * dpi_scale));

        ImGui::BeginChild(
            "SettingsPanel",
            ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders,
            ImGuiWindowFlags_AlwaysVerticalScrollbar);

        // Header row: Settings title + Back / Close Settings button
        ImGui::AlignTextToFramePadding();
        ImGui::Text("Settings");
        ImGui::SameLine();
        {
            const float back_w = 148.0f * dpi_scale;
            const float avail = ImGui::GetContentRegionAvail().x;
            if (avail > back_w) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - back_w);
            }
            ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColNvGreenActive);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.06f, 0.07f, 1.0f));
            if (ImGui::Button("Back / Close Settings", ImVec2(back_w, 32.0f * dpi_scale))) {
                settings_open = false;
                rebinding_hotkey = false;
                slider_editing = false;
                MarkDirty(2);
            }
            ImGui::PopStyleColor(4);
        }
        ImGui::Separator();
        ImGui::Spacing();

        const float total_w = ImGui::GetContentRegionAvail().x;
        const float col_gap = 24.0f * dpi_scale;
        const bool two_cols = (total_w >= 700.0f * dpi_scale);
        const float col_w = two_cols ? std::max(260.0f * dpi_scale, (total_w - col_gap) * 0.5f) : total_w;

        auto DrawSettingNote = [](const char* note) {
            ImGui::PushStyleColor(ImGuiCol_Text, kColTextMuted);
            ImGui::TextWrapped("%s", note);
            ImGui::PopStyleColor();
            ImGui::Spacing();
        };

        // Left Settings Column: Video & Replay Memory + Auto-Fit
        ImGui::BeginChild(
            "SettingsLeftCol",
            ImVec2(col_w, 0.0f),
            ImGuiChildFlags_AutoResizeY,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImGui::TextColored(kColTextMuted, "VIDEO & REPLAY MEMORY");
        ImGui::Separator();

        if (ImGui::Button("Auto-Fit Safe Settings", ImVec2(-1.0f, 34.0f * dpi_scale))) {
            if (callbacks.on_auto_fit) {
                callbacks.on_auto_fit();
            }
        }
        DrawSettingNote(
            "One click picks safe quality and replay length so your games stay smooth and your PC doesn't run out of memory.");

        // Compute live memory/bitrate status from working_config so dragging updates immediately
        const double est_mb = static_cast<double>(working_config.replay_minutes) *
                              HardwareGuardrails::ComputeBitrateMBPerMin(working_config.bitrate_mbps);
        const uint64_t safe_mb = snapshot.guardrails.safe_ram_budget_mb > 0
            ? snapshot.guardrails.safe_ram_budget_mb
            : snapshot.hardware.safe_replay_ram_mb;
        const bool live_exceeds_ram = (safe_mb > 0 && est_mb > static_cast<double>(safe_mb));
        const bool live_amber_ram = (safe_mb > 0 && est_mb > static_cast<double>(safe_mb) * 0.75);

        ImVec4 ram_col = kColNvGreen;
        if (live_exceeds_ram) {
            ram_col = kColRed;
        } else if (live_amber_ram) {
            ram_col = kColAmber;
        }

        ImGui::Text("Replay Timer");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, ram_col);
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, ram_col);
        if (ImGui::SliderInt("##ReplayMinutes", &working_config.replay_minutes, kMinReplayMinutes, kMaxReplayMinutes, "%d min")) {
            ApplyBitrateGuesstimate(true);
        }
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemActive()) {
            slider_editing = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            ApplyBitrateGuesstimate(true);
            CommitConfigChange();
        }
        if (ImGui::IsItemDeactivated()) {
            slider_editing = false;
        }

        // Live estimated MB/GB readout vs safe RAM budget
        const double live_est_mb = static_cast<double>(working_config.replay_minutes) *
                                   (static_cast<double>(working_config.bitrate_mbps) * 7.5);
        ImVec4 live_ram_col = kColNvGreen;
        if (safe_mb > 0 && live_est_mb > static_cast<double>(safe_mb)) {
            live_ram_col = kColRed;
        } else if (safe_mb > 0 && live_est_mb > static_cast<double>(safe_mb) * 0.75) {
            live_ram_col = kColAmber;
        }
        ImGui::TextColored(
            live_ram_col,
            "Estimated RAM: %s / %s safe limit",
            FormatMegabytesHuman(live_est_mb).c_str(),
            FormatMegabytesHuman(static_cast<double>(safe_mb)).c_str());
        ImGui::TextColored(
            kColTextMuted,
            "(Higher FPS, resolution, and replay length use more RAM)");
        DrawSettingNote(
            "How many past minutes Instant Replay keeps ready in memory. Longer clips use more RAM, with no drive writes until you press Save.");

        // Resolution dropdown
        ImGui::Text("Resolution");
        ImGui::SetNextItemWidth(-1.0f);
        const ResolutionPreset res_items[] = {
            ResolutionPreset::MatchGame,
            ResolutionPreset::UHD_4K,
            ResolutionPreset::QHD_1440p,
            ResolutionPreset::FHD_1080p,
            ResolutionPreset::HD_720p
        };
        if (ImGui::BeginCombo("##Resolution", ResolutionPresetLabel(working_config.resolution))) {
            for (ResolutionPreset item : res_items) {
                const bool selected = (working_config.resolution == item);
                if (ImGui::Selectable(ResolutionPresetLabel(item), selected)) {
                    working_config.resolution = item;
                    ApplyBitrateGuesstimate(false);
                    CommitConfigChange();
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        DrawSettingNote(
            "How sharp your saved videos are. 'Match Game' records at your game's exact size; lower choices make smaller files.");

        // 30-240 FPS slider + compact quick-tap preset pills
        ImGui::Text("Frame Rate (FPS)");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::SliderInt("##FpsSlider", &working_config.fps, 30, 240, "%d FPS")) {
            ApplyBitrateGuesstimate(false);
        }
        if (ImGui::IsItemActive()) {
            slider_editing = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            ApplyBitrateGuesstimate(false);
            CommitConfigChange();
        }
        if (ImGui::IsItemDeactivated()) {
            slider_editing = false;
        }
        {
            const int fps_options[6] = {30, 60, 120, 144, 180, 240};
            const float avail_w = ImGui::GetContentRegionAvail().x;
            const float spacing = ImGui::GetStyle().ItemSpacing.x;
            const int per_row = (avail_w >= 6.0f * (52.0f * dpi_scale) + 5.0f * spacing) ? 6 : 3;
            const float each_w = std::max(44.0f * dpi_scale, (avail_w - spacing * static_cast<float>(per_row - 1)) / static_cast<float>(per_row));
            for (int i = 0; i < 6; ++i) {
                if ((i % per_row) != 0) {
                    ImGui::SameLine();
                }
                const int fps_val = fps_options[i];
                const bool active = (working_config.fps == fps_val);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.06f, 0.07f, 1.0f));
                }
                const std::string lbl = std::to_string(fps_val);
                ImGui::PushID(fps_val);
                if (ImGui::Button(lbl.c_str(), ImVec2(each_w, 0.0f))) {
                    if (working_config.fps != fps_val) {
                        working_config.fps = fps_val;
                        ApplyBitrateGuesstimate(false);
                        CommitConfigChange();
                    }
                }
                ImGui::PopID();
                if (active) {
                    ImGui::PopStyleColor(3);
                }
            }
        }
        ImGui::TextColored(
            kColTextMuted,
            "Frame budget: %.1f ms per frame",
            HardwareGuardrails::ComputeFrameBudgetMs(working_config.fps));
        DrawSettingNote(
            "How smooth motion looks in your clips. 60 FPS is great for most games; 120-240 FPS is extra smooth for fast action and slow-motion.");

        // Quality / Bitrate slider (color-coded) + live guesstimate readout
        const double post_est_mb = static_cast<double>(working_config.replay_minutes) *
                                   (static_cast<double>(working_config.bitrate_mbps) * 7.5);
        ImVec4 bitrate_col = kColNvGreen;
        if ((safe_mb > 0 && post_est_mb > static_cast<double>(safe_mb)) || working_config.bitrate_mbps >= 60) {
            bitrate_col = kColRed;
        } else if ((safe_mb > 0 && post_est_mb > static_cast<double>(safe_mb) * 0.75) || working_config.bitrate_mbps >= 40) {
            bitrate_col = kColAmber;
        }
        ImGui::Text("Video Quality (Bitrate)");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, bitrate_col);
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, bitrate_col);
        ImGui::SliderInt("##BitrateMbps", &working_config.bitrate_mbps, 5, 80, "%d Mbps");
        ImGui::PopStyleColor(2);
        if (ImGui::IsItemActive()) {
            slider_editing = true;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            CommitConfigChange();
        }
        if (ImGui::IsItemDeactivated()) {
            slider_editing = false;
        }
        ImGui::TextColored(
            kColTextMuted,
            "Uses ~%.0f MB per minute of video",
            HardwareGuardrails::ComputeBitrateMBPerMin(working_config.bitrate_mbps));
        {
            const int rec_mbps = HardwareGuardrails::RecommendedBitrateMbps(
                working_config.resolution,
                working_config.fps,
                working_config.replay_minutes,
                0);
            ImGui::TextColored(
                kColNvGreen,
                "Guesstimate for %s / %d FPS / %d min: %d Mbps (you can drag to override)",
                ShortResolutionLabel(working_config.resolution),
                working_config.fps,
                working_config.replay_minutes,
                rec_mbps);
        }
        DrawSettingNote(
            "How crisp and detailed the picture looks. Higher numbers look sharper during fast motion, but take up more space.");

        // NVENC preset selector (P1-P5)
        ImGui::Text("Encoder Speed vs. Quality");
        ImGui::SetNextItemWidth(-1.0f);
        const NvencPreset preset_items[] = {
            NvencPreset::P1,
            NvencPreset::P2,
            NvencPreset::P3,
            NvencPreset::P4,
            NvencPreset::P5
        };
        if (ImGui::BeginCombo("##NvencPreset", NvencPresetLabel(working_config.nvenc_preset))) {
            for (NvencPreset p : preset_items) {
                const bool selected = (working_config.nvenc_preset == p);
                if (ImGui::Selectable(NvencPresetLabel(p), selected)) {
                    working_config.nvenc_preset = p;
                    CommitConfigChange();
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        DrawSettingNote(
            "P1 is lightest on your graphics card; P5 looks slightly cleaner. P3 is the best everyday balance.");

        if (ImGui::Checkbox("Auto-lower quality if encoder falls behind", &working_config.auto_step_down_preset)) {
            CommitConfigChange();
        }
        DrawSettingNote(
            "If your graphics card gets overloaded for 3+ seconds, NVClip automatically lowers the encoder preset to prevent stutters.");

        if (ImGui::Checkbox("Show mouse cursor in clips", &working_config.capture_cursor)) {
            CommitConfigChange();
        }
        DrawSettingNote(
            "Turn on to show your mouse pointer in videos; leave off for clean gameplay.");

        if (ImGui::Checkbox("Allow desktop recording", &working_config.allow_desktop_capture)) {
            CommitConfigChange();
        }
        DrawSettingNote(
            "Off by default for privacy. Only turn this on if you want NVClip to record your Windows desktop or full screen when a game isn't open.");

        ImGui::EndChild();

        if (two_cols) {
            ImGui::SameLine(0.0f, col_gap);
        } else {
            ImGui::Spacing();
        }

        // Right Settings Column: Audio Tracks + Save Folder & Hotkey
        ImGui::BeginChild(
            "SettingsRightCol",
            ImVec2(col_w, 0.0f),
            ImGuiChildFlags_AutoResizeY,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        ImGui::TextColored(kColTextMuted, "AUDIO TRACKS");
        ImGui::Separator();

        if (ImGui::Checkbox("Game Audio", &working_config.audio_game_enabled)) {
            CommitConfigChange();
        }
        DrawSettingNote(
            "Records sound from your game on its own separate audio track so you can adjust it later.");

        if (ImGui::Checkbox("Voice Chat / Discord", &working_config.audio_voice_enabled)) {
            CommitConfigChange();
        }
        if (working_config.audio_voice_enabled) {
            std::string current_voice_name = "Default Output Device";
            for (const auto& dev : snapshot.output_devices) {
                if (dev.id == working_config.voice_device_id) {
                    current_voice_name = dev.name;
                    break;
                }
            }
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##VoiceDevice", current_voice_name.c_str())) {
                if (ImGui::Selectable("Default Output Device", working_config.voice_device_id.empty())) {
                    working_config.voice_device_id.clear();
                    CommitConfigChange();
                }
                for (const auto& dev : snapshot.output_devices) {
                    const bool selected = (dev.id == working_config.voice_device_id);
                    const std::string label = dev.is_default ? (dev.name + " (Default)") : dev.name;
                    ImGui::PushID(dev.id.c_str());
                    if (ImGui::Selectable(label.c_str(), selected)) {
                        working_config.voice_device_id = dev.id;
                        CommitConfigChange();
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        DrawSettingNote(
            "Records friends in Discord or voice chat on a separate track. Pick the headset or speakers your voice chat plays through.");

        if (ImGui::Checkbox("Microphone", &working_config.audio_mic_enabled)) {
            CommitConfigChange();
        }
        if (working_config.audio_mic_enabled) {
            std::string current_mic_name = "Default Microphone";
            for (const auto& dev : snapshot.input_devices) {
                if (dev.id == working_config.mic_device_id) {
                    current_mic_name = dev.name;
                    break;
                }
            }
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::BeginCombo("##MicDevice", current_mic_name.c_str())) {
                if (ImGui::Selectable("Default Microphone", working_config.mic_device_id.empty())) {
                    working_config.mic_device_id.clear();
                    CommitConfigChange();
                }
                for (const auto& dev : snapshot.input_devices) {
                    const bool selected = (dev.id == working_config.mic_device_id);
                    const std::string label = dev.is_default ? (dev.name + " (Default)") : dev.name;
                    ImGui::PushID(dev.id.c_str());
                    if (ImGui::Selectable(label.c_str(), selected)) {
                        working_config.mic_device_id = dev.id;
                        CommitConfigChange();
                    }
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        DrawSettingNote(
            "Records your own voice on its own separate track so you can adjust or mute it in a video editor.");

        ImGui::Spacing();
        ImGui::TextColored(kColTextMuted, "SAVE FOLDER & HOTKEY");
        ImGui::Separator();

        ImGui::Text("Save Folder");
        const std::string folder_display = working_config.save_folder.empty()
            ? "(Default Videos/NVClip)"
            : working_config.save_folder;
        ImGui::TextWrapped("%s", folder_display.c_str());
        ImGui::TextColored(
            kColTextMuted,
            "Free disk space: %s",
            FormatBytesHuman(snapshot.free_disk_bytes).c_str());

        if (ImGui::Button("Choose Save Folder...", ImVec2(-1.0f, 32.0f * dpi_scale))) {
            const std::string picked = PickFolderDialog(hwnd, working_config.save_folder);
            if (!picked.empty() && picked != working_config.save_folder) {
                working_config.save_folder = picked;
                CommitConfigChange();
            }
        }
        DrawSettingNote(
            "Where finished MP4 clips and preview pictures are saved on your PC.");

        ImGui::Text(
            "Save Replay Hotkey: %s",
            FormatHotkeyText(working_config.hotkey_vk, working_config.hotkey_modifiers).c_str());

        if (rebinding_hotkey) {
            ImGui::PushStyleColor(ImGuiCol_Button, kColAmber);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.06f, 0.07f, 1.0f));
            if (ImGui::Button("Press any key... (Esc to cancel)", ImVec2(-1.0f, 32.0f * dpi_scale))) {
                rebinding_hotkey = false;
            }
            ImGui::PopStyleColor(2);
        } else {
            if (ImGui::Button("Rebind Hotkey", ImVec2(-1.0f, 32.0f * dpi_scale))) {
                rebinding_hotkey = true;
                MarkDirty(2);
            }
        }
        DrawSettingNote(
            "The key you press mid-game to instantly save the last few minutes of gameplay.");

        ImGui::Spacing();
        ImGui::TextColored(kColTextMuted, "UPDATES");
        ImGui::Separator();
        ImGui::Text("Installed version: v%s", kAppVersion);

        ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColNvGreenActive);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.06f, 0.07f, 1.0f));
        if (ImGui::Button("Download Latest Update (NVClip-Setup.exe)", ImVec2(-1.0f, 34.0f * dpi_scale))) {
            ShellExecuteW(hwnd, L"open", kLatestInstallerUrl, nullptr, nullptr, SW_SHOWNORMAL);
            toast_message = "Opened latest NVClip-Setup.exe download in your browser.";
            toast_is_error = false;
            toast_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            MarkDirty(2);
        }
        ImGui::PopStyleColor(4);

        if (ImGui::Button("View Releases on GitHub", ImVec2(-1.0f, 30.0f * dpi_scale))) {
            ShellExecuteW(hwnd, L"open", kLatestReleasePageUrl, nullptr, nullptr, SW_SHOWNORMAL);
        }
        DrawSettingNote(
            "Downloads the newest NVClip installer straight from GitHub. Run it to update without losing your clips or settings.");

        ImGui::EndChild();

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void DrawEmbeddedPlayerPane(float player_height) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(12.0f * dpi_scale, 10.0f * dpi_scale));

        ImGui::BeginChild(
            "EmbeddedPlayerPane",
            ImVec2(0.0f, player_height),
            ImGuiChildFlags_Borders,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

        // Header row: clip title + crisp rounded X Close button
        const float close_btn_sz = std::max(26.0f * dpi_scale, ImGui::GetFrameHeight());
        {
            const float avail_title_w = std::max(40.0f, ImGui::GetContentRegionAvail().x - close_btn_sz - 10.0f * dpi_scale);
            ImGui::AlignTextToFramePadding();
            ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + avail_title_w);
            ImGui::TextUnformatted(player_title.c_str());
            ImGui::PopTextWrapPos();

            ImGui::SameLine();
            const float rem_w = ImGui::GetContentRegionAvail().x;
            if (rem_w > close_btn_sz) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem_w - close_btn_sz);
            }
            if (IconButton(
                    "##ClosePlayer",
                    DrawIconClose,
                    ImVec2(close_btn_sz, close_btn_sz),
                    "Close video")) {
                ClosePlayer();
                ImGui::EndChild();
                ImGui::PopStyleVar(2);
                ImGui::PopStyleColor();
                return;
            }
        }

        if (!player_error.empty()) {
            UpdateMpvChildWindow(MpvRect{});
            ImGui::Spacing();
            DrawInlineBadgeBanner("MpvErr", kColAmber, "Player Notice:", player_error, dpi_scale);
            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
            return;
        }

        const ImGuiStyle& st = ImGui::GetStyle();
        const float inner_w = ImGui::GetContentRegionAvail().x;
        const float t_btn_h = std::max(30.0f * dpi_scale, ImGui::GetFrameHeight() * 1.1f);
        const float icon_btn_w = t_btn_h * 1.15f;
        const float play_btn_w = t_btn_h * 1.6f;
        const float speed_btn_w = 48.0f * dpi_scale;
        const float mute_btn_w = t_btn_h * 1.1f;
        const float vol_slider_w = 72.0f * dpi_scale;
        const float gap = st.ItemSpacing.x;

        const float left_cluster_w = icon_btn_w * 6.0f + play_btn_w + gap * 6.0f;
        const float right_cluster_w = speed_btn_w * 3.0f + mute_btn_w + vol_slider_w + gap * 4.0f;
        const bool dock_wraps = (left_cluster_w + right_cluster_w + 16.0f * dpi_scale > inner_w);

        const float scrubber_h = 22.0f * dpi_scale;
        const float row_b_h = dock_wraps ? (t_btn_h * 2.0f + st.ItemSpacing.y) : t_btn_h;
        const float dock_h = scrubber_h + st.ItemSpacing.y * 2.0f + row_b_h + 4.0f * dpi_scale;

        // Strictly bound video surface ABOVE the bottom dock so mpv_hwnd never overlaps controls
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        const float video_h = std::max(80.0f * dpi_scale, avail.y - dock_h);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("MpvVideoSurface", ImVec2(std::max(1.0f, avail.x), video_h));

        MpvRect rect;
        rect.x = static_cast<int>(std::lround(origin.x));
        rect.y = static_cast<int>(std::lround(origin.y));
        rect.w = static_cast<int>(std::lround(avail.x));
        rect.h = static_cast<int>(std::lround(video_h));
        rect.visible = (rect.w > 16 && rect.h > 16);
        UpdateMpvChildWindow(rect);

        const bool can_control = (mpv != nullptr && mpv_api.loaded && player_error.empty());
        ImGui::BeginDisabled(!can_control);
        {
            // Row A: Scrubber / Progress Bar
            const std::string pos_str = FormatDurationMMSS(player_pos_sec);
            const std::string dur_str = FormatDurationMMSS(player_dur_sec);
            const float time_w = std::max(ImGui::CalcTextSize("00:00").x, ImGui::CalcTextSize(dur_str.c_str()).x) + 4.0f * dpi_scale;

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(kColTextMuted, "%s", pos_str.c_str());
            ImGui::SameLine(0.0f, 8.0f * dpi_scale);

            const float bar_w = std::max(40.0f * dpi_scale, ImGui::GetContentRegionAvail().x - time_w - 8.0f * dpi_scale);
            ImGui::InvisibleButton("##SeekScrubber", ImVec2(bar_w, scrubber_h));
            const ImVec2 bar_min = ImGui::GetItemRectMin();
            const ImVec2 bar_max = ImGui::GetItemRectMax();
            const bool bar_hovered = ImGui::IsItemHovered();
            const bool bar_active = ImGui::IsItemActive();

            const double dur = std::max(0.001, player_dur_sec);
            double frac = std::clamp(player_pos_sec / dur, 0.0, 1.0);

            if (bar_active && player_dur_sec > 0.0) {
                player_seeking = true;
                const float mouse_x = ImGui::GetIO().MousePos.x;
                const double target_frac = std::clamp(
                    static_cast<double>((mouse_x - bar_min.x) / std::max(1.0f, bar_max.x - bar_min.x)),
                    0.0,
                    1.0);
                const double target_sec = target_frac * player_dur_sec;
                player_pos_sec = target_sec;
                frac = target_frac;
                if (last_scrub_seek_sec < 0.0 || std::fabs(target_sec - last_scrub_seek_sec) >= 0.05) {
                    SeekPlayerAbsolute(target_sec);
                }
            } else if (player_seeking) {
                player_seeking = false;
                if (ImGui::IsItemDeactivatedAfterEdit() || ImGui::IsMouseReleased(ImGuiMouseButton_Left)) {
                    SeekPlayerAbsolute(player_pos_sec);
                }
            }

            if (bar_hovered && player_dur_sec > 0.0) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                const float mouse_x = ImGui::GetIO().MousePos.x;
                const double hover_frac = std::clamp(
                    static_cast<double>((mouse_x - bar_min.x) / std::max(1.0f, bar_max.x - bar_min.x)),
                    0.0,
                    1.0);
                ImGui::SetTooltip("%s", FormatDurationMMSS(hover_frac * player_dur_sec).c_str());
            }

            // Draw custom rounded scrubber track, NVIDIA green progress fill, and knob
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float cy = (bar_min.y + bar_max.y) * 0.5f;
                const float track_h = (bar_hovered || bar_active) ? (6.0f * dpi_scale) : (4.5f * dpi_scale);
                const float half_h = track_h * 0.5f;
                const float fill_x = bar_min.x + static_cast<float>(frac) * (bar_max.x - bar_min.x);

                dl->AddRectFilled(
                    ImVec2(bar_min.x, cy - half_h),
                    ImVec2(bar_max.x, cy + half_h),
                    ImGui::GetColorU32(kColBgCard),
                    half_h);
                if (fill_x > bar_min.x + 1.0f) {
                    dl->AddRectFilled(
                        ImVec2(bar_min.x, cy - half_h),
                        ImVec2(fill_x, cy + half_h),
                        ImGui::GetColorU32(kColNvGreen),
                        half_h);
                }
                if (bar_hovered || bar_active) {
                    const float knob_r = bar_active ? (7.5f * dpi_scale) : (6.5f * dpi_scale);
                    dl->AddCircleFilled(
                        ImVec2(fill_x, cy),
                        knob_r,
                        ImGui::GetColorU32(kColNvGreenHover),
                        16);
                }
            }

            ImGui::SameLine(0.0f, 8.0f * dpi_scale);
            ImGui::TextColored(kColTextMuted, "%s", dur_str.c_str());

            // Row B: Standard Transport Buttons + Speed + Volume
            if (IconButton("##BtnRestart", DrawIconRestart, ImVec2(icon_btn_w, t_btn_h), "Restart (00:00)")) {
                SeekPlayerAbsolute(0.0);
            }
            ImGui::SameLine();
            if (IconButton("##BtnBack5", DrawIconRewind, ImVec2(icon_btn_w, t_btn_h), "Back 5 seconds (Left Arrow)")) {
                SeekPlayerRelative(-5.0);
            }
            ImGui::SameLine();
            if (IconButton("##BtnStepBack", DrawIconStepBack, ImVec2(icon_btn_w, t_btn_h), "Previous frame (,)")) {
                StepPlayerFrame(false);
            }
            ImGui::SameLine();

            // Larger green Play / Pause pill
            ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, kColNvGreenActive);
            auto draw_play_pause = [paused = player_paused](ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
                if (paused) {
                    DrawIconPlay(dl, c, s, col);
                } else {
                    DrawIconPause(dl, c, s, col);
                }
            };
            if (IconButton(
                    "##BtnPlayPause",
                    draw_play_pause,
                    ImVec2(play_btn_w, t_btn_h),
                    player_paused ? "Play (Space)" : "Pause (Space)",
                    ImVec4(0.05f, 0.06f, 0.07f, 1.0f))) {
                SetPlayerPaused(!player_paused);
            }
            ImGui::PopStyleColor(3);
            ImGui::SameLine();

            if (IconButton("##BtnStepFwd", DrawIconStepForward, ImVec2(icon_btn_w, t_btn_h), "Next frame (.)")) {
                StepPlayerFrame(true);
            }
            ImGui::SameLine();
            if (IconButton("##BtnFwd5", DrawIconFastForward, ImVec2(icon_btn_w, t_btn_h), "Forward 5 seconds (Right Arrow)")) {
                SeekPlayerRelative(5.0);
            }
            ImGui::SameLine();
            if (IconButton("##BtnStop", DrawIconStop, ImVec2(icon_btn_w, t_btn_h), "Stop and rewind")) {
                StopAndRewindPlayer();
            }

            // Right cluster: Speed pills + Mute + Volume slider (wraps cleanly on narrow viewers)
            if (!dock_wraps) {
                ImGui::SameLine();
                const float rem = ImGui::GetContentRegionAvail().x;
                if (rem > right_cluster_w) {
                    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + rem - right_cluster_w);
                }
            }

            struct SpeedBtn {
                float val;
                const char* label;
                const char* mpv_str;
                const char* tip;
            };
            const SpeedBtn speeds[3] = {
                {0.25f, "0.25x", "0.25", "Quarter speed (deep smooth sound; click Mute for silent slo-mo)"},
                {0.50f, "0.5x",  "0.5",  "Half speed slow-motion"},
                {1.00f, "1x",    "1.0",  "Normal speed"}
            };
            for (const auto& sp : speeds) {
                const bool active = (std::fabs(player_speed - sp.val) < 0.02f);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.06f, 0.07f, 1.0f));
                }
                if (ImGui::Button(sp.label, ImVec2(speed_btn_w, t_btn_h))) {
                    SetPlayerSpeed(sp.val, sp.mpv_str);
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("%s", sp.tip);
                }
                if (active) {
                    ImGui::PopStyleColor(3);
                }
                ImGui::SameLine();
            }

            auto draw_vol = [muted = player_muted](ImDrawList* dl, ImVec2 c, float s, ImU32 col) {
                DrawIconVolume(dl, c, s, col, muted);
            };
            if (IconButton(
                    "##BtnMute",
                    draw_vol,
                    ImVec2(mute_btn_w, t_btn_h),
                    player_muted ? "Unmute (M)" : "Mute (M)")) {
                SetPlayerMuted(!player_muted);
            }
            ImGui::SameLine();

            ImGui::SetNextItemWidth(vol_slider_w);
            float vol_ui = player_muted ? 0.0f : player_volume;
            if (ImGui::SliderFloat("##PlayerVol", &vol_ui, 0.0f, 100.0f, "%.0f%%")) {
                if (player_muted && vol_ui > 0.0f) {
                    SetPlayerMuted(false);
                }
                SetPlayerVolume(vol_ui);
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Playback volume");
            }
        }
        ImGui::EndDisabled();

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void DrawClipRail() {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgPanel);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * dpi_scale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * dpi_scale, 12.0f * dpi_scale));

        ImGui::BeginChild(
            "ClipRailPane",
            ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders,
            ImGuiWindowFlags_AlwaysVerticalScrollbar);

        // Header row
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(
            kColTextMuted,
            "SAVED CLIPS (%zu)",
            snapshot.clips.size());
        ImGui::SameLine();
        {
            const float btn_w = 80.0f * dpi_scale;
            const float avail = ImGui::GetContentRegionAvail().x;
            if (avail > btn_w) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + avail - btn_w);
            }
            if (ImGui::Button("Refresh", ImVec2(btn_w, 0.0f))) {
                if (callbacks.on_refresh_clips) {
                    callbacks.on_refresh_clips();
                }
            }
        }
        ImGui::Separator();

        if (snapshot.clips.empty()) {
            ImGui::Spacing();
            ImGui::TextColored(
                kColTextMuted,
                "No clips saved yet. Turn on Instant Replay or press Record to capture gameplay.");
        }

        // Render newest first (sort index order without mutating snapshot)
        std::vector<size_t> order(snapshot.clips.size());
        for (size_t i = 0; i < order.size(); ++i) {
            order[i] = i;
        }
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return snapshot.clips[a].created_unix_time > snapshot.clips[b].created_unix_time;
        });

        const auto now = std::chrono::steady_clock::now();
        if (!pending_delete_clip_id.empty() && now >= pending_delete_deadline) {
            pending_delete_clip_id.clear();
        }

        for (size_t idx : order) {
            const ClipMeta& clip = snapshot.clips[idx];
            ImGui::PushID(clip.id.c_str());

            ImGui::PushStyleColor(ImGuiCol_ChildBg, kColBgCard);
            ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f * dpi_scale);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * dpi_scale, 10.0f * dpi_scale));

            ImGui::BeginChild(
                "ClipCard",
                ImVec2(0.0f, 0.0f),
                ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

            const float card_inner_w = std::max(160.0f, ImGui::GetContentRegionAvail().x);
            const float thumb_w = std::min(128.0f * dpi_scale, card_inner_w * 0.42f);
            const float thumb_h = thumb_w * (9.0f / 16.0f);
            const bool playing_this = (player_open && player_clip_id == clip.id);

            // Top Row: Clickable Thumbnail on left + Wrapped Metadata on right
            {
                if (ImGui::InvisibleButton("##ThumbPlayBtn", ImVec2(thumb_w, thumb_h))) {
                    OpenClipInPlayer(clip);
                }
                const ImVec2 t_min = ImGui::GetItemRectMin();
                const ImVec2 t_max = ImGui::GetItemRectMax();
                const bool thumb_hovered = ImGui::IsItemHovered();
                ImDrawList* dl = ImGui::GetWindowDrawList();

                uint32_t tex_w = 0;
                uint32_t tex_h = 0;
                ID3D11ShaderResourceView* srv = GetOrLoadThumbnail(clip, tex_w, tex_h);
                if (srv) {
                    dl->AddImageRounded(
                        ToImTextureID(srv),
                        t_min,
                        t_max,
                        ImVec2(0, 0),
                        ImVec2(1, 1),
                        IM_COL32_WHITE,
                        4.0f * dpi_scale);
                } else {
                    dl->AddRectFilled(
                        t_min,
                        t_max,
                        ImGui::GetColorU32(kColBgMain),
                        4.0f * dpi_scale);
                    const char* placeholder = "No Preview";
                    const ImVec2 ts = ImGui::CalcTextSize(placeholder);
                    dl->AddText(
                        ImVec2(t_min.x + (thumb_w - ts.x) * 0.5f, t_min.y + (thumb_h - ts.y) * 0.5f),
                        ImGui::GetColorU32(kColTextMuted),
                        placeholder);
                }

                // Subtle border + hover play emblem
                const ImVec4 border_col = playing_this ? kColNvGreen : (thumb_hovered ? kColNvGreenHover : kColBorder);
                dl->AddRect(
                    t_min,
                    t_max,
                    ImGui::GetColorU32(border_col),
                    4.0f * dpi_scale,
                    0,
                    (playing_this || thumb_hovered) ? (1.5f * dpi_scale) : 1.0f);

                if (thumb_hovered) {
                    ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                    const ImVec2 tc((t_min.x + t_max.x) * 0.5f, (t_min.y + t_max.y) * 0.5f);
                    const float pr = std::min(thumb_w, thumb_h) * 0.28f;
                    dl->AddCircleFilled(tc, pr, IM_COL32(14, 16, 20, 195), 24);
                    DrawIconPlay(dl, ImVec2(tc.x + 1.5f * dpi_scale, tc.y), pr * 1.1f, IM_COL32(255, 255, 255, 240));
                    ImGui::SetTooltip("Click to watch clip");
                }
            }

            ImGui::SameLine(0.0f, 10.0f * dpi_scale);

            // Right: Wrapped Metadata (never clips off the right edge)
            ImGui::BeginGroup();
            {
                const float meta_wrap = ImGui::GetCursorPosX() + std::max(60.0f, ImGui::GetContentRegionAvail().x);
                ImGui::PushTextWrapPos(meta_wrap);

                const std::string game = clip.game_name.empty() ? "Desktop" : clip.game_name;
                ImGui::TextWrapped("%s", game.c_str());

                const std::string dur = FormatDurationMMSS(clip.duration_seconds);
                const std::string size_str = FormatBytesHuman(clip.file_size_bytes);
                if (clip.width > 0 && clip.height > 0) {
                    ImGui::TextColored(
                        kColTextMuted,
                        "%s | %s",
                        dur.c_str(),
                        size_str.c_str());
                    ImGui::TextColored(
                        kColTextMuted,
                        "%ux%u · %u FPS",
                        clip.width,
                        clip.height,
                        clip.fps);
                } else {
                    ImGui::TextColored(
                        kColTextMuted,
                        "%s | %s",
                        dur.c_str(),
                        size_str.c_str());
                }

                // Dropped-frame health badge
                {
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const float line_h = ImGui::GetTextLineHeight();
                    const float r = 4.0f * dpi_scale;
                    const ImVec4 bcol = HealthColor(clip.health_badge);
                    DrawStatusDot(
                        ImGui::GetWindowDrawList(),
                        ImVec2(p.x + r, p.y + line_h * 0.5f),
                        r,
                        bcol);
                    ImGui::Dummy(ImVec2(r * 2.2f, line_h));
                    ImGui::SameLine(0.0f, 5.0f * dpi_scale);

                    ImGui::PushStyleColor(ImGuiCol_Text, bcol);
                    if (clip.dropped_frames == 0 && clip.health_badge == HealthLevel::Green) {
                        ImGui::TextWrapped("Smooth");
                    } else if (clip.health_badge == HealthLevel::Amber) {
                        ImGui::TextWrapped(
                            "Minor drops (%llu)",
                            static_cast<unsigned long long>(clip.dropped_frames));
                    } else {
                        ImGui::TextWrapped(
                            "Dropped %llu",
                            static_cast<unsigned long long>(clip.dropped_frames));
                    }
                    ImGui::PopStyleColor();
                }

                ImGui::PopTextWrapPos();
            }
            ImGui::EndGroup();

            // Bottom Row: 3 fixed equal-width columns (Play, Folder, Delete / Delete?)
            ImGui::Spacing();
            {
                const float row_w = ImGui::GetContentRegionAvail().x;
                const float sp_x = ImGui::GetStyle().ItemSpacing.x;
                const float act_h = std::max(30.0f * dpi_scale, ImGui::GetFrameHeight() * 1.05f);
                const float third_w = std::max(44.0f, (row_w - sp_x * 2.0f) / 3.0f);
                const ImVec4 dark_fg(0.05f, 0.06f, 0.07f, 1.0f);

                if (playing_this) {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColNvGreen);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, kColNvGreenHover);
                }
                if (IconTextButton(
                        "##CardPlay",
                        DrawIconPlay,
                        "Play",
                        ImVec2(third_w, act_h),
                        dpi_scale,
                        "Watch clip with slow-motion & frame step",
                        playing_this ? dark_fg : kColText)) {
                    OpenClipInPlayer(clip);
                }
                if (playing_this) {
                    ImGui::PopStyleColor(2);
                }

                ImGui::SameLine();
                if (IconTextButton(
                        "##CardFolder",
                        DrawIconFolder,
                        "Folder",
                        ImVec2(third_w, act_h),
                        dpi_scale,
                        "Show clip in File Explorer",
                        kColText)) {
                    const std::wstring wfile = Utf8ToWide(clip.file_path);
                    if (!wfile.empty() && GetFileAttributesW(wfile.c_str()) != INVALID_FILE_ATTRIBUTES) {
                        const std::wstring args = L"/select,\"" + wfile + L"\"";
                        ShellExecuteW(hwnd, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
                    } else if (!working_config.save_folder.empty()) {
                        const std::wstring wdir = Utf8ToWide(working_config.save_folder);
                        ShellExecuteW(hwnd, L"explore", wdir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                    }
                }

                ImGui::SameLine();
                const bool armed_delete = (pending_delete_clip_id == clip.id);
                if (armed_delete) {
                    ImGui::PushStyleColor(ImGuiCol_Button, kColRed);
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.35f, 0.37f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.75f, 0.18f, 0.20f, 1.0f));
                }
                const bool del_clicked = IconTextButton(
                    "##CardDelete",
                    DrawIconTrash,
                    armed_delete ? "Delete?" : "Delete",
                    ImVec2(third_w, act_h),
                    dpi_scale,
                    armed_delete ? "Click again to delete permanently" : "Delete clip from disk",
                    armed_delete ? kColText : kColRed);
                if (armed_delete) {
                    ImGui::PopStyleColor(3);
                }
                if (del_clicked) {
                    if (armed_delete) {
                        if (player_open && player_clip_id == clip.id) {
                            ClosePlayer();
                        }
                        pending_delete_clip_id.clear();
                        if (callbacks.on_delete_clip) {
                            callbacks.on_delete_clip(clip.id);
                        }
                    } else {
                        pending_delete_clip_id = clip.id;
                        pending_delete_deadline = now + std::chrono::seconds(4);
                    }
                } else if (armed_delete &&
                           ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                           !ImGui::IsItemHovered()) {
                    pending_delete_clip_id.clear();
                }
            }

            ImGui::EndChild();
            ImGui::PopStyleVar(2);
            ImGui::PopStyleColor();
            ImGui::PopID();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    }

    void DrawUi() {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->WorkPos);
        ImGui::SetNextWindowSize(vp->WorkSize);

        constexpr ImGuiWindowFlags kRootFlags =
            ImGuiWindowFlags_NoTitleBar |
            ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoNavFocus |
            ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoScrollWithMouse;

        ImGui::Begin("NVClipRoot", nullptr, kRootFlags);

        DrawTopBar();
        DrawBanners();

        if (settings_open) {
            UpdateMpvChildWindow(MpvRect{});
            DrawSettingsPanel();
        } else {
            const float total_w = ImGui::GetContentRegionAvail().x;
            const float spacing_x = ImGui::GetStyle().ItemSpacing.x;
            const float right_w = std::min(
                total_w * 0.44f,
                std::clamp(total_w * 0.36f, 260.0f * dpi_scale, 460.0f * dpi_scale));
            const float left_w = std::max(260.0f * dpi_scale, total_w - right_w - spacing_x);

            // Left column: Video Screen Viewer on top + Compact Capture Bar below
            ImGui::BeginChild(
                "LeftMainColumn",
                ImVec2(left_w, 0.0f),
                ImGuiChildFlags_None,
                ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
            {
                const float avail_h = ImGui::GetContentRegionAvail().y;
                const float spacing_y = ImGui::GetStyle().ItemSpacing.y;
                const float capture_bar_h = ComputeCompactCaptureBarHeight(left_w);
                const float viewer_h = std::max(160.0f * dpi_scale, avail_h - capture_bar_h - spacing_y);

                if (player_open) {
                    DrawEmbeddedPlayerPane(viewer_h);
                } else {
                    UpdateMpvChildWindow(MpvRect{});
                    DrawViewerPlaceholder(viewer_h);
                }
                DrawCompactCaptureBar(capture_bar_h);
            }
            ImGui::EndChild();

            ImGui::SameLine();

            // Right column: Saved Videos rail filling full height
            DrawClipRail();
        }

        ImGui::End();
    }

    void RenderFrame() {
        if (!imgui_initialized || !d3d_device || !d3d_context || !swap_chain) {
            return;
        }

        if (pending_resize_w > 0 && pending_resize_h > 0) {
            main_rtv.Reset();
            swap_chain->ResizeBuffers(0, pending_resize_w, pending_resize_h, DXGI_FORMAT_UNKNOWN, 0);
            CreateRenderTarget();
            pending_resize_w = 0;
            pending_resize_h = 0;
            last_mpv_rect = MpvRect{};
        }

        if (!main_rtv) {
            return;
        }

        ProcessPendingUpdates();

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        DrawUi();

        ImGui::Render();
        const float clear_col[4] = {kColBgMain.x, kColBgMain.y, kColBgMain.z, 1.0f};
        d3d_context->OMSetRenderTargets(1, main_rtv.GetAddressOf(), nullptr);
        d3d_context->ClearRenderTargetView(main_rtv.Get(), clear_col);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        const HRESULT present_hr = swap_chain->Present(1, 0);
        if (present_hr == DXGI_ERROR_DEVICE_REMOVED || present_hr == DXGI_ERROR_DEVICE_RESET) {
            // Recreate UI D3D11 device cleanly if adapter reset occurs
            ImGui_ImplDX11_Shutdown();
            CleanupDeviceD3D();
            thumbnail_cache.clear();
            if (CreateDeviceD3D(hwnd)) {
                ImGui_ImplDX11_Init(d3d_device.Get(), d3d_context.Get());
            }
        }
    }

    LRESULT HandleMessage(HWND target_hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg_taskbar_created != 0 && msg == msg_taskbar_created) {
            tray_icon_added = false;
            AddTrayIcon();
            return 0;
        }

        if (rebinding_hotkey && (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)) {
            const uint32_t vk = static_cast<uint32_t>(wParam);
            if (vk == VK_ESCAPE) {
                rebinding_hotkey = false;
                MarkDirty(2);
                return 0;
            }
            if (!IsModifierKey(vk)) {
                uint32_t mods = 0;
                if (GetKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
                if (GetKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
                if (GetKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;

                rebinding_hotkey = false;
                working_config.hotkey_vk = vk;
                working_config.hotkey_modifiers = mods;
                RegisterSaveHotkey(vk, mods);
                CommitConfigChange();
                MarkDirty(2);
                return 0;
            }
        }

        if (settings_open && !rebinding_hotkey && msg == WM_KEYDOWN && wParam == VK_ESCAPE) {
            settings_open = false;
            slider_editing = false;
            MarkDirty(2);
            return 0;
        }

        if (player_open && !settings_open && !rebinding_hotkey && msg == WM_KEYDOWN &&
            (!imgui_initialized || !ImGui::GetIO().WantTextInput)) {
            switch (wParam) {
                case VK_SPACE:
                    SetPlayerPaused(!player_paused);
                    return 0;
                case VK_LEFT:
                    SeekPlayerRelative(-5.0);
                    return 0;
                case VK_RIGHT:
                    SeekPlayerRelative(5.0);
                    return 0;
                case VK_OEM_COMMA:
                    StepPlayerFrame(false);
                    return 0;
                case VK_OEM_PERIOD:
                    StepPlayerFrame(true);
                    return 0;
                case 'M':
                    SetPlayerMuted(!player_muted);
                    return 0;
                default:
                    break;
            }
        }

        if (ImGui_ImplWin32_WndProcHandler(target_hwnd, msg, wParam, lParam)) {
            MarkDirty(2);
            return 1;
        }

        switch (msg) {
            case WM_SIZE:
                if (wParam != SIZE_MINIMIZED) {
                    pending_resize_w = static_cast<UINT>(LOWORD(lParam));
                    pending_resize_h = static_cast<UINT>(HIWORD(lParam));
                    MarkDirty(3);
                }
                return 0;

            case WM_GETMINMAXINFO: {
                auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
                if (mmi) {
                    RECT rc_work{};
                    GetMonitorWorkAreaForWindow(target_hwnd, rc_work);
                    const LONG work_w = std::max<LONG>(480, rc_work.right - rc_work.left);
                    const LONG work_h = std::max<LONG>(360, rc_work.bottom - rc_work.top);
                    mmi->ptMinTrackSize.x = std::min<LONG>(static_cast<LONG>(840.0f * dpi_scale), std::max<LONG>(480, work_w - 40));
                    mmi->ptMinTrackSize.y = std::min<LONG>(static_cast<LONG>(540.0f * dpi_scale), std::max<LONG>(360, work_h - 40));
                }
                return 0;
            }

            case WM_HOTKEY:
                if (static_cast<int>(wParam) == kSaveHotkeyId && !rebinding_hotkey) {
                    if (snapshot.hardware.hardware_eligible && callbacks.on_save_instant_replay) {
                        callbacks.on_save_instant_replay();
                    }
                    MarkDirty(2);
                }
                return 0;

            case kMsgMpvClicked:
                if (player_open && !settings_open && mpv) {
                    SetPlayerPaused(!player_paused);
                }
                MarkDirty(2);
                return 0;

            case kMsgTrayIcon: {
                const UINT tray_evt = LOWORD(lParam);
                if (tray_evt == WM_LBUTTONUP || tray_evt == WM_LBUTTONDBLCLK) {
                    RestoreFromTray();
                } else if (tray_evt == WM_RBUTTONUP || tray_evt == WM_CONTEXTMENU) {
                    ShowTrayContextMenu();
                }
                return 0;
            }

            case WM_TIMER:
                if (wParam == kUiTimerId) {
                    if (player_open && !player_paused) {
                        SyncMpvStatus();
                    }
                    const bool visible = IsWindowVisible(target_hwnd) && !IsIconic(target_hwnd);
                    const bool active_view =
                        visible &&
                        ((snapshot.recording_state == RecordingState::ReplayActive) ||
                         (snapshot.recording_state == RecordingState::ManualRecording) ||
                         (player_open && !player_paused) ||
                         !toast_message.empty() ||
                         !pending_delete_clip_id.empty());
                    if (active_view) {
                        MarkDirty(1);
                    }
                }
                return 0;

            case kMsgSnapshotUpdated:
            case kMsgClipSaved:
                MarkDirty(2);
                return 0;

            case WM_MOUSEMOVE:
            case WM_LBUTTONDOWN:
            case WM_LBUTTONUP:
            case WM_RBUTTONDOWN:
            case WM_RBUTTONUP:
            case WM_MBUTTONDOWN:
            case WM_MBUTTONUP:
            case WM_MOUSEWHEEL:
            case WM_MOUSEHWHEEL:
            case WM_KEYDOWN:
            case WM_KEYUP:
            case WM_SYSKEYDOWN:
            case WM_SYSKEYUP:
            case WM_CHAR:
            case WM_SETFOCUS:
            case WM_KILLFOCUS:
            case WM_ACTIVATE:
            case WM_PAINT:
                MarkDirty(2);
                break;

            case WM_DPICHANGED: {
                const UINT new_dpi = HIWORD(wParam);
                const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
                if (new_dpi > 0) {
                    dpi_scale = std::max(1.0f, static_cast<float>(new_dpi) / 96.0f);
                    if (imgui_initialized) {
                        BuildNvTheme(dpi_scale);
                        ImGui::GetIO().FontGlobalScale = dpi_scale / std::max(0.5f, base_font_dpi_scale);
                    }
                }
                last_mpv_rect = MpvRect{};
                if (suggested) {
                    SetWindowPos(
                        target_hwnd,
                        nullptr,
                        suggested->left,
                        suggested->top,
                        suggested->right - suggested->left,
                        suggested->bottom - suggested->top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                }
                MarkDirty(3);
                return 0;
            }

            case WM_QUERYENDSESSION:
                return TRUE;

            case WM_ENDSESSION:
                if (wParam) {
                    allow_real_close = true;
                    RemoveTrayIcon();
                }
                return 0;

            case WM_CLOSE:
                if (!allow_real_close) {
                    HideToTray();
                    return 0;
                }
                DestroyWindow(target_hwnd);
                return 0;

            case WM_DESTROY:
                PostQuitMessage(0);
                return 0;

            default:
                break;
        }

        return DefWindowProcW(target_hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        Impl* self = nullptr;
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            self = static_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            if (self) {
                self->hwnd = hwnd;
            }
        } else {
            self = reinterpret_cast<Impl*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (self) {
            return self->HandleMessage(hwnd, msg, wParam, lParam);
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
};

UiShell::UiShell() : impl_(std::make_unique<Impl>()) {}

UiShell::~UiShell() {
    Shutdown();
}

bool UiShell::Initialize(HINSTANCE hInstance, const AppConfig& initial_config, UiCallbacks callbacks) {
    if (!impl_ || impl_->initialized) {
        return false;
    }

    impl_->hinstance = hInstance ? hInstance : GetModuleHandleW(nullptr);
    impl_->callbacks = std::move(callbacks);
    impl_->working_config = initial_config;
    impl_->snapshot.config = initial_config;

    // Register main window class
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = Impl::StaticWndProc;
    wc.hInstance = impl_->hinstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = LoadIconW(nullptr, IDI_APPLICATION);
    wc.lpszClassName = kMainWindowClassName;

    if (!RegisterClassExW(&wc)) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    }
    impl_->main_class_registered = true;

    // Register child host class for libmpv
    WNDCLASSEXW mpv_wc{};
    mpv_wc.cbSize = sizeof(WNDCLASSEXW);
    mpv_wc.style = CS_DBLCLKS;
    mpv_wc.lpfnWndProc = MpvHostWndProc;
    mpv_wc.hInstance = impl_->hinstance;
    mpv_wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    mpv_wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    mpv_wc.lpszClassName = kMpvHostClassName;

    if (!RegisterClassExW(&mpv_wc)) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            Shutdown();
            return false;
        }
    }
    impl_->mpv_class_registered = true;

    // Determine initial DPI scale and clamp window inside monitor work area
    const HDC screen_dc = GetDC(nullptr);
    const int log_pixels_x = screen_dc ? GetDeviceCaps(screen_dc, LOGPIXELSX) : 96;
    if (screen_dc) {
        ReleaseDC(nullptr, screen_dc);
    }
    impl_->dpi_scale = std::max(1.0f, static_cast<float>(log_pixels_x) / 96.0f);

    RECT rc_work{};
    GetMonitorWorkAreaForWindow(nullptr, rc_work);
    const int work_w = std::max<int>(640, rc_work.right - rc_work.left);
    const int work_h = std::max<int>(480, rc_work.bottom - rc_work.top);

    int init_w = std::min(static_cast<int>(std::lround(1280.0f * impl_->dpi_scale)), static_cast<int>(std::floor(work_w * 0.90)));
    int init_h = std::min(static_cast<int>(std::lround(780.0f * impl_->dpi_scale)), static_cast<int>(std::floor(work_h * 0.90)));
    int init_x = rc_work.left + (work_w - init_w) / 2;
    int init_y = rc_work.top + (work_h - init_h) / 2;

    HWND main_hwnd = CreateWindowExW(
        0,
        kMainWindowClassName,
        L"NVClip",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        init_x,
        init_y,
        init_w,
        init_h,
        nullptr,
        nullptr,
        impl_->hinstance,
        impl_.get());

    if (!main_hwnd) {
        Shutdown();
        return false;
    }
    impl_->hwnd = main_hwnd;

    const UINT win_dpi = GetDpiForWindow(main_hwnd);
    if (win_dpi > 0) {
        impl_->dpi_scale = std::max(1.0f, static_cast<float>(win_dpi) / 96.0f);
        GetMonitorWorkAreaForWindow(main_hwnd, rc_work);
        const int mon_w = std::max<int>(640, rc_work.right - rc_work.left);
        const int mon_h = std::max<int>(480, rc_work.bottom - rc_work.top);
        const int clamped_w = std::min(static_cast<int>(std::lround(1280.0f * impl_->dpi_scale)), static_cast<int>(std::floor(mon_w * 0.90)));
        const int clamped_h = std::min(static_cast<int>(std::lround(780.0f * impl_->dpi_scale)), static_cast<int>(std::floor(mon_h * 0.90)));
        const int clamped_x = rc_work.left + (mon_w - clamped_w) / 2;
        const int clamped_y = rc_work.top + (mon_h - clamped_h) / 2;
        SetWindowPos(main_hwnd, nullptr, clamped_x, clamped_y, clamped_w, clamped_h, SWP_NOZORDER | SWP_NOACTIVATE);
    }

    // Request Windows 10/11 dark title bar
    const BOOL dark_mode = TRUE;
    DwmSetWindowAttribute(main_hwnd, kDwmUseImmersiveDarkMode, &dark_mode, sizeof(dark_mode));

    // Create native child HWND for libmpv (kept hidden until a clip plays)
    impl_->mpv_hwnd = CreateWindowExW(
        0,
        kMpvHostClassName,
        L"",
        WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0,
        0,
        100,
        100,
        main_hwnd,
        nullptr,
        impl_->hinstance,
        nullptr);
    if (impl_->mpv_hwnd) {
        ShowWindow(impl_->mpv_hwnd, SW_HIDE);
    }

    // Create dedicated D3D11 device + SwapChain for UI
    if (!impl_->CreateDeviceD3D(main_hwnd)) {
        Shutdown();
        return false;
    }

    // Setup Dear ImGui context + Win32/DX11 backends
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    // Never write imgui.ini or imgui_log.txt into current working directory / Program Files
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    impl_->base_font_dpi_scale = impl_->dpi_scale;

    // Load clean Segoe UI font if available, else default
    const wchar_t* segoe_path = L"C:\\Windows\\Fonts\\segoeui.ttf";
    if (GetFileAttributesW(segoe_path) != INVALID_FILE_ATTRIBUTES) {
        ImFontConfig font_cfg;
        font_cfg.OversampleH = 2;
        font_cfg.OversampleV = 2;
        io.Fonts->AddFontFromFileTTF(
            "C:\\Windows\\Fonts\\segoeui.ttf",
            16.5f * impl_->base_font_dpi_scale,
            &font_cfg);
    } else {
        io.Fonts->AddFontDefault();
    }

    impl_->BuildNvTheme(impl_->dpi_scale);

    if (!ImGui_ImplWin32_Init(main_hwnd) ||
        !ImGui_ImplDX11_Init(impl_->d3d_device.Get(), impl_->d3d_context.Get())) {
        ImGui::DestroyContext();
        Shutdown();
        return false;
    }
    impl_->imgui_initialized = true;

    // Register global save hotkey on the UI message loop thread
    impl_->RegisterSaveHotkey(initial_config.hotkey_vk, initial_config.hotkey_modifiers);

    // 250 ms timer for live status / buffer / playback readout when active
    SetTimer(main_hwnd, kUiTimerId, kUiTimerIntervalMs, nullptr);

    impl_->msg_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");

    ShowWindow(main_hwnd, SW_SHOWDEFAULT);
    UpdateWindow(main_hwnd);
    impl_->AddTrayIcon();

    impl_->initialized = true;
    impl_->MarkDirty(3);
    return true;
}

void UiShell::RunMessageLoop() {
    if (!impl_ || !impl_->initialized || !impl_->hwnd) {
        return;
    }

    bool quit_requested = false;
    while (!quit_requested) {
        MSG msg{};
        if (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                quit_requested = true;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);

            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    quit_requested = true;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (quit_requested) {
                break;
            }
        } else if (impl_->frames_to_render <= 0) {
            // Sleep with near-zero CPU and GPU until the next input, snapshot, timer, or hotkey
            WaitMessage();
            continue;
        }

        if (impl_->frames_to_render > 0) {
            if (!IsIconic(impl_->hwnd) && IsWindowVisible(impl_->hwnd)) {
                impl_->RenderFrame();
            }
            --impl_->frames_to_render;
        }
    }
}

void UiShell::Shutdown() {
    if (!impl_ || impl_->shutting_down) {
        return;
    }
    impl_->shutting_down = true;

    // 1. Destroy libmpv instance & unload DLL
    if (impl_->mpv && impl_->mpv_api.loaded) {
        impl_->mpv_api.terminate_destroy(impl_->mpv);
        impl_->mpv = nullptr;
    }
    impl_->mpv_api.Unload();

    // 2. Destroy native mpv child HWND
    if (impl_->mpv_hwnd) {
        DestroyWindow(impl_->mpv_hwnd);
        impl_->mpv_hwnd = nullptr;
    }

    // 3. Release cached SRV textures and WIC factory
    impl_->thumbnail_cache.clear();
    impl_->wic_factory.Reset();

    // 4. Shutdown ImGui backends & context
    if (impl_->imgui_initialized) {
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        impl_->imgui_initialized = false;
    }

    // 5. Release D3D11 resources
    impl_->CleanupDeviceD3D();

    // 6. Remove system tray icon, unregister global hotkey, stop timer, destroy main HWND
    impl_->RemoveTrayIcon();
    if (impl_->hwnd) {
        KillTimer(impl_->hwnd, kUiTimerId);
        impl_->UnregisterSaveHotkey();
        if (IsWindow(impl_->hwnd)) {
            DestroyWindow(impl_->hwnd);
        }
        impl_->hwnd = nullptr;
    }

    if (impl_->mpv_class_registered && impl_->hinstance) {
        UnregisterClassW(kMpvHostClassName, impl_->hinstance);
        impl_->mpv_class_registered = false;
    }
    if (impl_->main_class_registered && impl_->hinstance) {
        UnregisterClassW(kMainWindowClassName, impl_->hinstance);
        impl_->main_class_registered = false;
    }

    impl_->initialized = false;
}

void UiShell::UpdateSnapshot(const UiSnapshot& snapshot) {
    if (!impl_) {
        return;
    }
    HWND target_hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        impl_->pending_snapshot = snapshot;
        impl_->has_pending_snapshot = true;
        target_hwnd = impl_->hwnd;
    }
    if (target_hwnd && IsWindow(target_hwnd)) {
        PostMessageW(target_hwnd, kMsgSnapshotUpdated, 0, 0);
    }
}

void UiShell::NotifyClipSaved(const SaveResult& result) {
    if (!impl_) {
        return;
    }
    HWND target_hwnd = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->snapshot_mutex);
        impl_->pending_save_notifications.push_back(result);
        target_hwnd = impl_->hwnd;
    }
    if (target_hwnd && IsWindow(target_hwnd)) {
        PostMessageW(target_hwnd, kMsgClipSaved, 0, 0);
    }
}

HWND UiShell::GetMainHwnd() const {
    return impl_ ? impl_->hwnd : nullptr;
}

AppConfig UiShell::LoadConfig() {
    AppConfig cfg;
    try {
        const std::filesystem::path cfg_path = GetConfigFilePath();
        std::error_code ec;
        if (!std::filesystem::exists(cfg_path, ec)) {
            cfg.save_folder = GetDefaultSaveFolder();
            return cfg;
        }

        std::ifstream ifs(cfg_path, std::ios::in | std::ios::binary);
        if (!ifs.is_open()) {
            cfg.save_folder = GetDefaultSaveFolder();
            return cfg;
        }

        const nlohmann::json j = nlohmann::json::parse(ifs, nullptr, false);
        if (!j.is_object()) {
            cfg.save_folder = GetDefaultSaveFolder();
            return cfg;
        }

        auto get_bool = [&](const char* key, bool& dst) {
            if (j.contains(key) && j[key].is_boolean()) {
                dst = j[key].get<bool>();
            }
        };
        auto get_int = [&](const char* key, int& dst) {
            if (j.contains(key) && j[key].is_number_integer()) {
                dst = j[key].get<int>();
            }
        };
        auto get_u32 = [&](const char* key, uint32_t& dst) {
            if (j.contains(key) && j[key].is_number_unsigned()) {
                dst = j[key].get<uint32_t>();
            } else if (j.contains(key) && j[key].is_number_integer()) {
                const int64_t val = j[key].get<int64_t>();
                if (val >= 0) {
                    dst = static_cast<uint32_t>(val);
                }
            }
        };
        auto get_str = [&](const char* key, std::string& dst) {
            if (j.contains(key) && j[key].is_string()) {
                dst = j[key].get<std::string>();
            }
        };

        get_bool("instant_replay_enabled", cfg.instant_replay_enabled);
        get_int("replay_minutes", cfg.replay_minutes);
        cfg.replay_minutes = std::clamp(cfg.replay_minutes, kMinReplayMinutes, kMaxReplayMinutes);

        int res_val = static_cast<int>(cfg.resolution);
        get_int("resolution", res_val);
        if (res_val >= static_cast<int>(ResolutionPreset::MatchGame) &&
            res_val <= static_cast<int>(ResolutionPreset::HD_720p)) {
            cfg.resolution = static_cast<ResolutionPreset>(res_val);
        }

        get_int("fps", cfg.fps);
        cfg.fps = std::clamp(cfg.fps, 30, 240);

        get_int("bitrate_mbps", cfg.bitrate_mbps);
        cfg.bitrate_mbps = std::clamp(cfg.bitrate_mbps, 5, 120);

        int preset_val = static_cast<int>(cfg.nvenc_preset);
        get_int("nvenc_preset", preset_val);
        if (preset_val >= static_cast<int>(NvencPreset::P1) &&
            preset_val <= static_cast<int>(NvencPreset::P5)) {
            cfg.nvenc_preset = static_cast<NvencPreset>(preset_val);
        }

        get_int("b_frames", cfg.b_frames);
        cfg.b_frames = std::clamp(cfg.b_frames, 0, 2);

        get_bool("auto_step_down_preset", cfg.auto_step_down_preset);
        get_bool("capture_cursor", cfg.capture_cursor);
        get_bool("allow_desktop_capture", cfg.allow_desktop_capture);

        get_bool("audio_game_enabled", cfg.audio_game_enabled);
        get_bool("audio_voice_enabled", cfg.audio_voice_enabled);
        get_bool("audio_mic_enabled", cfg.audio_mic_enabled);
        get_str("voice_device_id", cfg.voice_device_id);
        get_str("mic_device_id", cfg.mic_device_id);

        get_str("save_folder", cfg.save_folder);
        if (cfg.save_folder.empty()) {
            cfg.save_folder = GetDefaultSaveFolder();
        }

        get_u32("hotkey_vk", cfg.hotkey_vk);
        if (cfg.hotkey_vk == 0) {
            cfg.hotkey_vk = VK_F10;
        }
        get_u32("hotkey_modifiers", cfg.hotkey_modifiers);
        cfg.hotkey_modifiers &= (MOD_CONTROL | MOD_ALT | MOD_SHIFT);
    } catch (...) {
        cfg = AppConfig{};
        cfg.save_folder = GetDefaultSaveFolder();
    }
    return cfg;
}

bool UiShell::SaveConfig(const AppConfig& config) {
    try {
        const std::filesystem::path cfg_path = GetConfigFilePath();
        const std::filesystem::path tmp_path = cfg_path.wstring() + L".tmp";

        nlohmann::json j = {
            {"instant_replay_enabled", config.instant_replay_enabled},
            {"replay_minutes", std::clamp(config.replay_minutes, kMinReplayMinutes, kMaxReplayMinutes)},
            {"resolution", static_cast<int>(config.resolution)},
            {"fps", config.fps},
            {"bitrate_mbps", config.bitrate_mbps},
            {"nvenc_preset", static_cast<int>(config.nvenc_preset)},
            {"b_frames", config.b_frames},
            {"auto_step_down_preset", config.auto_step_down_preset},
            {"capture_cursor", config.capture_cursor},
            {"allow_desktop_capture", config.allow_desktop_capture},
            {"audio_game_enabled", config.audio_game_enabled},
            {"audio_voice_enabled", config.audio_voice_enabled},
            {"audio_mic_enabled", config.audio_mic_enabled},
            {"voice_device_id", config.voice_device_id},
            {"mic_device_id", config.mic_device_id},
            {"save_folder", config.save_folder},
            {"hotkey_vk", config.hotkey_vk},
            {"hotkey_modifiers", config.hotkey_modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT)}
        };

        {
            std::ofstream ofs(tmp_path, std::ios::out | std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                return false;
            }
            const std::string serialized = j.dump(2);
            ofs.write(serialized.data(), static_cast<std::streamsize>(serialized.size()));
            ofs.flush();
            if (!ofs.good()) {
                return false;
            }
        }

        std::error_code ec;
        std::filesystem::rename(tmp_path, cfg_path, ec);
        if (ec) {
            // Fallback: replace directly if rename across existing file fails on some setups
            std::filesystem::remove(cfg_path, ec);
            ec.clear();
            std::filesystem::rename(tmp_path, cfg_path, ec);
            if (ec) {
                std::filesystem::remove(tmp_path, ec);
                return false;
            }
        }
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace nvclip
