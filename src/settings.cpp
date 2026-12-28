#include "settings.h"
#include "common.h"
#include "rs.h"

#include <cstdio>
#include <cmath>
#include <algorithm>
#include <cstdlib>
#include <string>

namespace r2w {

Settings g_settings;
bool g_first_person_game = false;

namespace {
constexpr const char* kSection = "Reflex2Warp";

template <class F>
void each(Settings& s, F&& f) {
    f("Enabled", s.enabled);
    f("ToggleKey", s.toggle_key);
    f("CalibrateKey", s.calibrate_key);
    f("TraceKey", s.trace_key);
    f("PresentMode", s.present_mode);
    f("PresentFpsCap", s.present_fps_cap);
    f("DrawAhead", s.draw_ahead);
    f("DrawAheadVertical", s.draw_vertical);
    f("DrawAheadMoreKey", s.ahead_more);
    f("DrawAheadLessKey", s.ahead_less);
    f("ShowEvenly", s.show_evenly);
    f("FrameGenerationMultiplier", s.fg_multiplier);
    f("LatencyReduction", s.latency_reduction);
    f("OutOfBandQueue", s.out_of_band_queue);
    f("PresentLowLatencyQueue", s.present_low_latency_queue);
    f("PresentQueuedFrames", s.present_queued_frames);
    f("FollowGameCamera", s.follow_game_camera);
    f("UE4Camera", s.ue4_camera);
    f("WarpMovement", s.warp_movement);
    f("WarpMovementThirdPerson", s.warp_movement_third_person);
    f("ProtectCharacter", s.protect_character);
    f("SensitivityAuto", s.sens_auto);
    f("SensitivityYaw", s.sens_yaw);
    f("SensitivityPitch", s.sens_pitch);
    f("InvertY", s.invert_y);
    f("AutoFov", s.auto_fov);
    f("Fov", s.fov);
    f("FovHorizontal", s.fov_horizontal);
    f("MaxAngle", s.max_angle);
    f("UseGameDepth", s.use_depth);
    f("PivotMode", s.pivot_mode);
    f("PivotDistance", s.pivot_distance);
    f("UseReflexMarkers", s.use_markers);
    f("PresentsAgo", s.presents_ago);
    f("SkipWhenCursorVisible", s.skip_when_cursor);
    f("SkipWhenNoDlss", s.skip_when_no_dlss);
    f("HudEnable", s.hud_enable);
    f("HudStreamline", s.hud_streamline);
    f("HudRepair", s.hud_repair);
    f("HudPatterns", s.hud_patterns);
    f("HudThreshold", s.hud_threshold);
    f("HudDilate", s.hud_dilate);
    f("HudMaxCoverage", s.hud_max_coverage);
    f("WeaponMask", s.weapon_mask);
    f("WeaponDepth", s.weapon_depth);
    f("FrameGenerationSupport", s.fg_support);
    f("CleanWarp", s.clean_warp);
    f("EdgeBlur", s.edge_blur);
    f("NearExclusion", s.near_exclude);
    f("GameSmoothingOff", s.game_smoothing_off);
    f("ViewTrace", s.view_trace);
}

// Reflex2Warp.ini next to the add-on's file (the game's folder; see module_folder).
const std::wstring& ini_path() {
    static const std::wstring path = module_folder(self_module()) + L"Reflex2Warp.ini";
    return path;
}

bool exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

void parse(const char* text, bool& v) { v = std::atoi(text) != 0; }
void parse(const char* text, int& v) { v = std::atoi(text); }
void parse(const char* text, float& v) { v = float(std::atof(text)); }
void format(char* out, size_t n, bool v) { std::snprintf(out, n, "%d", v ? 1 : 0); }
void format(char* out, size_t n, int v) { std::snprintf(out, n, "%d", v); }
void format(char* out, size_t n, float v) { std::snprintf(out, n, "%.6g", double(v)); }

// Atomic Heart (AtomicHeart-Win64-Shipping.exe): the estimate wandered between 0.3 and 2.6 m while walking.
bool first_person_executable() {
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return false;
    const wchar_t* slash = std::wcsrchr(path, L'\\');
    return _wcsnicmp(slash ? slash + 1 : path, L"AtomicHeart-", 12) == 0;
}

}  // namespace

static void read_settings() {
    std::wstring path = ini_path();
    // Earlier versions saved it in the folder the Windows loader lists for the add-on, which a mod loader may have
    // pointed elsewhere (REFramework's "_storage_"): read that one and save it next to the add-on.
    const std::wstring listed = listed_module_folder(self_module());
    const bool moved = !exists(path) && !listed.empty() && exists(listed + L"Reflex2Warp.ini");
    if (moved) path = listed + L"Reflex2Warp.ini";
    if (exists(path)) {
        each(g_settings, [&](const char* key, auto& value) {
            wchar_t wkey[64], wtext[64];
            MultiByteToWideChar(CP_UTF8, 0, key, -1, wkey, 64);
            if (!GetPrivateProfileStringW(L"Reflex2Warp", wkey, L"", wtext, 64, path.c_str())) return;
            char text[64];
            WideCharToMultiByte(CP_UTF8, 0, wtext, -1, text, sizeof(text), nullptr, nullptr);
            parse(text, value);
        });
        if (moved) {
            save_settings();
            logf(Log::info, "settings: read %s, saved to %s from now on", utf8(path).c_str(), utf8(ini_path()).c_str());
        }
        return;
    }
    // Earlier versions kept the settings in ReShade.ini.
    each(g_settings, [](const char* key, auto& value) {
        auto v = value;
        if (reshade::get_config_value(nullptr, kSection, key, v)) value = v;
    });
}

bool stop_mouse_smoothing(const std::wstring& folder) {
    struct Line {
        const wchar_t *file, *section, *key, *value;
    };
    static constexpr Line lines[] = {
        // The game has a switch of its own, on by default. With only the engine's off, its camera still eased.
        {L"Engine.ini", L"SystemSettings", L"ah.Input.EnableMouseSmoothing", L"0"},
        {L"Input.ini", L"/Script/Engine.InputSettings", L"bEnableMouseSmoothing", L"False"},
        {L"Input.ini", L"Engine.PlayerInput", L"bEnableMouseSmoothing", L"False"},
    };
    bool was_on = false;
    for (const Line& line : lines) {
        const std::wstring path = folder + line.file;
        wchar_t now[32];
        GetPrivateProfileStringW(line.section, line.key, L"", now, 32, path.c_str());
        if (_wcsicmp(now, line.value) == 0) continue;
        if (!WritePrivateProfileStringW(line.section, line.key, line.value, path.c_str())) {
            logf(Log::warning, "could not turn off the game's mouse smoothing in %s (error %lu)", utf8(path).c_str(), GetLastError());
            continue;
        }
        was_on |= &line == lines;
    }
    return was_on;
}

void load_settings() {
    read_settings();
    g_first_person_game = first_person_executable();
    wchar_t local[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH);
    if (g_first_person_game && g_settings.game_smoothing_off && n && n < MAX_PATH) {
        const std::wstring folder = std::wstring(local) + L"\\AtomicHeart\\Saved\\Config\\WindowsNoEditor\\";
        if (exists(folder) && stop_mouse_smoothing(folder))
            logf(Log::info, "turned off the game's mouse smoothing in %sEngine.ini, from its next start", utf8(folder).c_str());
    }
    if (g_first_person_game) logf(Log::info, "first-person game: the automatic third-person pivot is off, nearer than %.2f m is not warped", g_settings.near_exclude);
    auto& share = g_settings.draw_ahead;
    share = std::isfinite(share) ? std::round(std::clamp(share, 0.0f, 2.0f) * 100) / 100 : 0;
}

void save_settings() {
    std::string text = "[Reflex2Warp]\r\n";
    each(g_settings, [&](const char* key, auto& value) {
        char v[64];
        format(v, sizeof(v), value);
        text += key;
        text += '=';
        text += v;
        text += "\r\n";
    });
    // Written in one go (fast enough for the present thread), through a temporary file.
    const std::wstring path = ini_path(), temp = path + L".tmp";
    const HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    const BOOL ok = WriteFile(f, text.data(), DWORD(text.size()), &written, nullptr);
    CloseHandle(f);
    if (ok && written == text.size())
        MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    else
        DeleteFileW(temp.c_str());
}

}  // namespace r2w
