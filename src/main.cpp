// Reflex2Warp: NVIDIA Reflex 2 Frame Warp for DLSS games, as a ReShade add-on.
// Single-player games only: the add-on hooks the game's NVIDIA libraries.
#include "rs.h"
#include "camera.h"
#include "hooks.h"
#include "hud_capture.h"
#include "input_client.h"
#include "settings.h"
#include "warp.h"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>

extern "C" __declspec(dllexport) const char* NAME = "Reflex2Warp";
extern "C" __declspec(dllexport) const char* DESCRIPTION =
    "NVIDIA Reflex 2 Frame Warp in D3D12 DLSS games: each game frame is warped to the newest camera and shown at the "
    "display's refresh rate, with the HUD kept in place. Single-player games only.";

namespace r2w {

namespace {
HMODULE g_module = nullptr;
bool g_started = false;
bool g_settings_dirty = false;
int64_t g_settings_changed_qpc = 0;
}  // namespace

HMODULE self_module() { return g_module; }

void logf(Log level, const char* fmt, ...) {
    char text[1024];
    const int prefix = std::snprintf(text, sizeof(text), "Reflex2Warp: ");
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text + prefix, sizeof(text) - size_t(prefix), fmt, args);
    va_end(args);
    reshade::log::message(static_cast<reshade::log::level>(level), text);
}

namespace {

void start() {
    if (g_started) return;
    g_started = true;
    load_settings();
    hooks::init();
    if (!g_input.start()) logf(Log::warning, "mouse helper: %s", g_input.status());
}

// ----------------------------------------------------------------------------------------------------
// Events
// ----------------------------------------------------------------------------------------------------

void on_init_swapchain(reshade::api::swapchain* swapchain, bool) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    start();
    hud::on_init_swapchain(swapchain);
    g_warp.on_init_swapchain(swapchain);
}

void on_destroy_swapchain(reshade::api::swapchain* swapchain, bool) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    hud::on_destroy_swapchain(swapchain);
    g_warp.on_destroy_swapchain(swapchain);
}

void on_destroy_device(reshade::api::device* device) {
    if (device && device->get_api() == reshade::api::device_api::d3d12) g_warp.on_destroy_device(device);
}

void on_init_command_list(reshade::api::command_list* cmd_list) { g_warp.on_init_command_list(cmd_list); }

bool game_in_foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

void on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain, const reshade::api::rect*, const reshade::api::rect*,
                uint32_t, const reshade::api::rect*) {
    if (!swapchain || swapchain->get_device()->get_api() != reshade::api::device_api::d3d12) return;
    start();
    static bool trace_down = false;
    const int vk = g_settings.trace_key;
    const bool down = vk > 0 && vk < 256 && (GetAsyncKeyState(vk) & 0x8000) != 0;
    if (down && !trace_down && game_in_foreground()) hud::request_trace();
    trace_down = down;
    hud::on_present(g_warp.present_count());
    g_warp.on_present(queue, swapchain);
}

// After ReShade's effects and overlay: the own presentation captures the frame here.
void on_reshade_present(reshade::api::effect_runtime* runtime) { g_warp.on_reshade_present(runtime); }

// ----------------------------------------------------------------------------------------------------
// Settings panel (ReShade overlay, Add-ons tab)
// ----------------------------------------------------------------------------------------------------

void changed(bool c) {
    if (!c) return;
    g_settings_dirty = true;
    g_settings_changed_qpc = qpc_now();
}

const char* key_name(int vk) {
    static char name[32];
    if (vk >= VK_F1 && vk <= VK_F24) {
        std::snprintf(name, sizeof(name), "F%d", vk - VK_F1 + 1);
        return name;
    }
    std::snprintf(name, sizeof(name), "key 0x%02X", vk);
    return name;
}

void yes_no(const char* label, bool ok, const char* yes = "yes", const char* no = "no") {
    ImGui::Text("%s", label);
    ImGui::SameLine();
    ImGui::TextColored(ok ? ImVec4(0.4f, 0.9f, 0.4f, 1.0f) : ImVec4(1.0f, 0.55f, 0.3f, 1.0f), "%s", ok ? yes : no);
}

const ImVec4 kGood(0.4f, 0.9f, 0.4f, 1.0f), kWarn(1.0f, 0.55f, 0.3f, 1.0f);

void draw_third_person_settings(Settings& s) {
    ImGui::SeparatorText("Third-person games");
    ImGui::BeginDisabled(!s.use_depth || s.weapon_mask);
    changed(ImGui::Checkbox("Reduce character ghosting", &s.protect_character));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Keep the character steady during turns and sideways movement.\n"
                          "Works even with background motion smoothing off. Requires game depth.");

    const bool movement = s.follow_game_camera && s.warp_movement;
    ImGui::BeginDisabled(!movement);
    changed(ImGui::Checkbox("Smooth background motion as you move", &s.warp_movement_third_person));
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
        ImGui::SetTooltip("Enable this in third-person games to smooth the scenery as you walk, run or strafe.\n"
                          "With it off, Frame Warp only follows camera turns in third person.");

    if (s.protect_character && !s.use_depth)
        ImGui::TextWrapped("Reducing character ghosting needs game depth in Advanced > Camera.");
    else if (s.protect_character && s.weapon_mask)
        ImGui::TextWrapped("The first-person weapon mask in Advanced > HUD and weapon replaces character ghosting reduction.");
    if (!s.follow_game_camera)
        ImGui::TextWrapped("Camera following is off in Advanced > Camera.");
    else if (!s.warp_movement)
        ImGui::TextWrapped("Warp for movement is off in Advanced > Camera.");
}

void draw_clean_warp(Settings& s) {
    const char* modes[] = {"Off", "Auto (default)", "Prefer for small turns"};
    int mode = std::clamp(s.clean_warp, 0, 2);
    if (ImGui::Combo("Clean warp (experimental)", &mode, modes, 3, -1)) {
        s.clean_warp = mode;
        changed(true);
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip))
        ImGui::SetTooltip("May reduce dotted edges on small turns. Large turns and parallax keep late updates.\n"
                          "Auto requires recorded input at the target time. Prefer can also use a predicted view\n"
                          "and may increase input latency. Off keeps late updates on every frame.");
}

void draw_route_status(const WarpStatus& st, const Settings& s) {
    if (!s.enabled || s.clean_warp <= 0 || st.route_share[0] < 0.0f) return;
    ImGui::Text("Clean warp (last active second)  %.0f%%", st.route_share[0] * 100.0f);
    static const char* const reasons[] = {"", "off", "large turn", "parallax", "live or predicted input",
                                          "no character mask", "invalid camera", "runtime rejected fixed cameras", "consistent depth edges"};
    static_assert(sizeof(reasons) / sizeof(*reasons) == kRoutes);
    const float* most = std::max_element(st.route_share + 1, st.route_share + kRoutes);
    if (*most >= 0.005f) {
        ImGui::TextDisabled("Most common reason for late updates  %s (%.0f%%)", reasons[most - st.route_share], *most * 100.0f);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && ImGui::BeginTooltip()) {
            for (int i = 1; i < kRoutes; ++i)
                if (st.route_share[i] >= 0.005f) ImGui::Text("%s  %.0f%%", reasons[i], st.route_share[i] * 100.0f);
            ImGui::EndTooltip();
        }
    }
}

void draw_overlay(reshade::api::effect_runtime*) {
    const WarpStatus st = g_warp.status();
    const hooks::Info& info = hooks::g_info;
    Settings& s = g_settings;

    // Main settings
    ImGui::TextColored(st.warping ? kGood : ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "%s", st.state);
    changed(ImGui::Checkbox("Frame Warp on", &s.enabled));
    ImGui::SameLine();
    ImGui::TextDisabled("(%s toggles)", key_name(s.toggle_key));
    ImGui::TextWrapped("Single-player games only. Turn DLSS (super resolution) on; DLSS Frame Generation can stay on. Borderless or windowed mode.");
    {
        const char* modes[] = {"In the game's frames (game frame rate)", "Own presentation (display refresh rate)"};
        int mode = s.present_mode != 0 ? 1 : 0;
        if (ImGui::Combo("Presentation", &mode, modes, 2, -1)) {
            s.present_mode = mode;
            changed(true);
        }
        if (st.fg_on) {
            ImGui::PushStyleColor(ImGuiCol_Text, s.present_mode ? ImVec4(1.0f, 0.84f, 0.25f, 1.0f) : kGood);
            if (s.present_mode)
                ImGui::TextWrapped("DLSS Frame Generation detected. We recommend switching to \"In the game's frames\" for lower input latency.");
            else
                ImGui::TextWrapped("DLSS Frame Generation detected. \"In the game's frames\" is selected, as recommended for lower input latency.");
            ImGui::PopStyleColor();
        }
        // In the game's frames it applies without Frame Generation (with it, each picture advances by one interval).
        if (s.present_mode || !st.fg_on) {
            float percent = s.latency_reduction * 100.0f;
            if (ImGui::SliderFloat("Latency reduction", &percent, 0.0f, 100.0f, percent < 0.5f ? "0%% (smoothest)" : "%.0f%%", 0)) {
                s.latency_reduction = std::clamp(percent / 100.0f, 0.0f, 1.0f);
                changed(true);
            }
            if (!s.present_mode)
                ImGui::TextWrapped("0%% turns each frame towards newer input by one game frame at most (up to 16.7 ms), which keeps "
                                   "stretched edges small. Higher values aim closer to the latest input: lower latency, but fast turns "
                                   "stretch and mirror the screen's edges and can show near objects twice.");
            else if (st.fg_on)
                ImGui::TextWrapped("At 0%% each new picture starts at its own camera. Extra refreshes fill in motion. "
                                   "Higher values advance the view by up to one Frame Generation interval.");
            else
                ImGui::TextWrapped("0%% fills in camera motion between game frames. Higher values aim closer to the latest input "
                                   "and may stretch edges and the HUD. Direct DLSS limits prediction to reduce sudden jumps.");
        }
    }

    draw_third_person_settings(s);

    if (ImGui::CollapsingHeader("Status", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (st.overlay_mode) {
            if (st.fg_on)
                ImGui::Text("Game (Reflex) %.0f fps, including FG %.0f fps, overlay %.0f fps",
                            st.game_fps, st.picture_fps, st.presented_fps);
            else
                ImGui::Text("Game %.0f fps, presented %.0f fps", st.game_fps, st.presented_fps);
            if (st.overlay_shown) {
                const bool few = st.shown_fps < 0.7f * std::min(st.picture_fps, st.presented_fps);
                ImGui::SameLine();
                ImGui::TextColored(few ? kWarn : kGood, "  distinct pictures shown %.0f/s", st.shown_fps);
                ImGui::SameLine();
                ImGui::TextColored(st.late_share > 0.05f ? kWarn : kGood, "  late frames %.0f%%", st.late_share * 100.0f);
                ImGui::SameLine();
                ImGui::TextDisabled("  (frame delay %.0f ms, the presenter aims %.0f ms back)", st.show_delay_ms, st.aim_delay_ms);
            }
            if (st.overlay_shown && st.gpu_work_ms > 0.0f)
                ImGui::TextDisabled("  presenter GPU work: starts %.1f ms after it is submitted (90%%: %.1f ms), takes %.2f ms; %d frame%s queued ahead",
                                    st.gpu_wait_ms, st.gpu_wait_hi_ms, st.gpu_work_ms, st.queued_frames, st.queued_frames == 1 ? "" : "s");
            if (st.late_share > 0.05f && st.overlay_shown)
                ImGui::TextWrapped("Many late frames: the GPU is fully busy with the game. More frames queued ahead (Advanced > Presentation), "
                                   "running the game as administrator (realtime GPU priority), or a frame cap a little below what the game "
                                   "reaches lets the presenter keep up.");
        } else if (st.fg_on) {
            ImGui::Text("Game (Reflex) %.0f fps, including FG %.0f fps", st.game_fps, st.picture_fps);
        } else {
            ImGui::Text("Game %.0f fps", st.game_fps);
        }
        {
            const int follow = camera::follows_mouse();
            ImGui::Text("Game camera:");
            ImGui::SameLine();
            if (follow < 0 && (st.direct_camera || st.camera_match))
                ImGui::TextDisabled("waiting for camera motion and player input");
            else if (follow < 0)
                ImGui::TextDisabled("no game camera data (sensitivity and field of view come from the Advanced settings)");
            else
                ImGui::TextColored(follow ? kGood : kWarn, "%s%s", camera::follow_reason(),
                                   !follow && s.skip_when_camera_still ? " (Frame Warp paused)" : "");
            if (((st.overlay_mode && st.overlay_shown) || (!st.overlay_mode && s.enabled)) && st.turn_source) {
                const char* sources[] = {"", "the mouse",
                                         st.movement_warped ? "the game's camera (turning and movement)"
                                         : st.pivot > 0.0f  ? "the game's camera (turning around the character)"
                                                            : "the game's camera (turning)",
                                         "the game's camera, and the mouse past it"};
                ImGui::SameLine();
                ImGui::TextDisabled("  (last warp followed %s)", sources[std::clamp(st.turn_source, 0, 3)]);
            }
        }
        if (st.direct_camera) {
            if (!st.direct_matched && s.follow_game_camera)
                ImGui::TextColored(kWarn, "Direct DLSS  |  No matching camera. Skipping this correction.");
            else if (st.depth_source == DepthSource::none)
                ImGui::TextColored(kWarn, "Direct DLSS  |  No matching depth. Small turns only.");
            else
                ImGui::TextDisabled("Direct DLSS  |  Camera and depth paired. Fast turns are limited to reduce stretching.");
            const auto& t = st.turns;
            if (s.follow_game_camera && (!st.overlay_mode || s.latency_reduction == 0.0f) && t.count) {
                if (st.overlay_mode)
                    ImGui::Text("Last active second  |  Turn changes >= 0.25 px on %d/%d extra refreshes", t.changed, t.extra);
                else
                    ImGui::Text("Last active second  |  Turns >= 0.25 px at submission on %d/%d frames", t.active, t.count);
                ImGui::Text("Peak turn %.3f deg (est. %.1f px at centre)  |  Missing views %d/%d",
                            t.peak, t.peak_px, t.missing, t.count);
            }
        }
        ImGui::Text("Sensitivity: %.4f deg per count horizontally, %.4f vertically%s", std::fabs(st.sens_yaw), std::fabs(st.sens_pitch),
                    st.sens_pitch > 0.0f ? " (inverted)" : "");
        ImGui::SameLine();
        ImGui::TextDisabled("(%s)", st.sens_source);
        ImGui::Text("Field of view: %.1f deg vertically%s", st.vfov_deg, st.camera_match && s.auto_fov ? " (from the game)" : " (Advanced settings)");
        {
            const char* sources[] = {"none (the warp turns around the camera only)", "the game's (Streamline)", "the game's (from DLSS)"};
            const int ds = std::clamp(int(st.depth_source), 0, 2);
            ImGui::Text("Depth: %s", sources[ds]);
            if (st.pivot > 0.0f) {
                ImGui::SameLine();
                ImGui::Text("  third-person pivot %.2f units ahead%s", st.pivot, st.depth_pivot ? " (from scene depth)" : "");
            }
        }
        if (character_protection(s)) {
            if (st.character_mask)
                ImGui::Text("Last character mask  %s", st.character_motion ? "depth + motion vectors" : "depth only");
            else
                ImGui::TextWrapped("Character ghosting reduction is waiting for a third-person camera and depth data.");
        }
        draw_route_status(st, s);
        const char* hud = !s.hud_enable ? "off" : st.hud_guarded ? "waiting for a mask, showing the current picture without warp"
                          : st.hud_source == HudSource::none ? "no HUD separation" : hud_source_name(st.hud_source);
        ImGui::TextWrapped("HUD: %s", hud);
        if (s.hud_enable && st.hud_source == HudSource::streamline) {
            ImGui::SameLine();
            ImGui::TextDisabled(st.fg_reused_ui ? "(recent mask)" : st.fg_native_ui ? "(native UI alpha)" :
                                st.fg_paired_ui ? "(paired before interpolation)" : st.fg_on ? "(estimated original)" :
                                st.hud_stale ? "(tagged long ago)" :
                                st.hud_match == 2 ? "(this frame's)" : "(newest)");
        }
        if (s.hud_enable && st.hud_coverage >= 0.0f) {
            const bool good = st.hud_trusted && !st.big_ui;
            ImGui::TextColored(good ? kGood : kWarn, "Last HUD measurement  %.1f%% of the screen%s", st.hud_coverage * 100.0f,
                               st.big_ui ? " (large UI, warp paused)" : st.hud_trusted ? "" : " (over limit)");
        }
        if (st.fg_on) {
            if (!s.fg_support)
                ImGui::TextColored(kWarn, "DLSS Frame Generation is on: Frame Warp pauses (warping with it is off under Advanced).");
            else if (st.fg_steady && st.fg_reported)
                ImGui::TextColored(kGood, "DLSS Frame Generation: %ux matched to the game camera", st.fg_size);
            else if (st.fg_steady)
                ImGui::TextColored(st.fg_size > 1 ? kGood : kWarn, "DLSS Frame Generation: estimated %ux from observed presents", st.fg_size);
            else
                ImGui::TextColored(kWarn, "DLSS Frame Generation: waiting for stable frame markers");
        }
    }

    if (!ImGui::CollapsingHeader("Advanced", 0)) {
        if (g_settings_dirty && ms_since(g_settings_changed_qpc) > 500.0) {
            save_settings();
            g_settings_dirty = false;
        }
        return;
    }
    ImGui::Indent();

    if (ImGui::CollapsingHeader("Frame generation and artefacts", 0)) {
        changed(ImGui::Checkbox("Warp with DLSS Frame Generation on", &s.fg_support));
        ImGui::TextDisabled("Off: Frame Warp pauses while frame generation runs.");
        draw_clean_warp(s);
        changed(ImGui::SliderFloat("Edge blur", &s.edge_blur, 0.0f, 2.0f, s.edge_blur < 0.05f ? "off" : "%.1f", 0));
        ImGui::TextDisabled("Mirrors and softens the scenery at uncovered edges. Set to zero to disable.");
        changed(ImGui::SliderFloat("First-person near exclusion", &s.near_exclude, 0.0f, 2.0f, s.near_exclude < 0.01f ? "off" : "%.2f units", 0));
        ImGui::TextDisabled("First-person cameras only: what is nearer (hands, weapon) is not warped. Game units, usually metres.");
    }

    if (ImGui::CollapsingHeader("Details", 0)) {
        ImGui::Text("Frame Warp feature: %s", st.latewarp);
        yes_no("nvngx_latewarp.dll loaded by the game:", st.latewarp_dll_loaded);
        const wchar_t* folder = hooks::dlss_folder();
        if (folder && *folder) {
            char narrow[520];
            WideCharToMultiByte(CP_UTF8, 0, folder, -1, narrow, sizeof(narrow), nullptr, nullptr);
            ImGui::TextWrapped("DLSS folder (nvngx_latewarp.dll goes here): %s", narrow);
        } else {
            ImGui::TextWrapped("DLSS folder: nvngx_dlss.dll is not loaded yet.");
        }
        yes_no("NGX hooked:", info.ngx_hooked.load());
        ImGui::SameLine();
        ImGui::Text("  DLSS evaluations: %llu (last %.0f ms ago)", static_cast<unsigned long long>(info.dlss_calls.load()),
                    std::min(ms_since(info.dlss_qpc.load()), 99999.0));
        yes_no("Reflex markers:", info.marker_hooked.load() && info.marker_calls.load() > 0, "received", "none");
        ImGui::SameLine();
        ImGui::Text("  reference from markers this frame: %s", st.reference_from_markers ? "yes" : "no");
        yes_no("Streamline:", info.sl_hooked.load() && info.sl_constants_calls.load() > 0, "camera constants received", "no constants");
        if (info.ngx_camera_calls.load() > 0) yes_no("DLSS camera matrices:", true, "received");
        yes_no("Mouse helper:", g_input.alive(), g_input.status(), g_input.status());
        ImGui::Text("Frame %ux%u, camera pitch %.1f deg, camera data: %s", st.width, st.height, st.pitch_deg,
                    st.direct_matched ? "direct DLSS" : st.camera_match == 2 ? "this frame's" : st.camera_match == 1 ? "newest" : "none");
        ImGui::Text("Depth: %s", st.depth_source == DepthSource::dlss ? "DLSS depth copy" : st.depth_match == 2 ? "this frame's Streamline tag"
                               : st.depth_match == 1 ? "newest Streamline tag" : "no Streamline tag");
        {
            int samples = 0;
            const float estimate = camera::pivot_estimate(&samples);
            ImGui::Text("Third-person pivot estimate: %.2f units (%d turns measured)", estimate, samples);
            const camera::Sensitivity m = camera::measured();
            ImGui::Text("Measured sensitivity: horizontal %.5f (%d stretches), vertical %.5f (%d)", m.yaw, m.yaw_samples, m.pitch, m.pitch_samples);
        }
        if (st.overlay_mode) {
            yes_no("Own presentation:", st.overlay_shown, "shown", "not shown");
            ImGui::SameLine();
            ImGui::TextWrapped("(%s)", st.overlay);
            ImGui::TextWrapped("Presenter queue: %s; %llu frames shown", st.queue, static_cast<unsigned long long>(st.presented));
        }
        const hud::Status hs = hud::status();
        ImGui::Text("HUD copies: back buffer %llu, final texture %llu, before compute %llu, dropped %llu; Streamline HUD-less tags %llu",
                    static_cast<unsigned long long>(hs.captures_backbuffer), static_cast<unsigned long long>(hs.captures_final),
                    static_cast<unsigned long long>(hs.captures_compute), static_cast<unsigned long long>(hs.invalidated),
                    static_cast<unsigned long long>(info.sl_tag_calls.load()));
        ImGui::Text("Frames warped: %llu, recording %.2f ms, %s device", static_cast<unsigned long long>(st.frames_warped), st.record_ms,
                    st.proxy_device ? "ReShade proxy" : "native");
    }

    if (ImGui::CollapsingHeader("Presentation", 0)) {
        changed(ImGui::SliderInt("Presented frames per second", &s.present_fps_cap, 0, 500, s.present_fps_cap ? "%d fps" : "display refresh", 0));
        changed(ImGui::Checkbox("Tell the NVIDIA driver the presenter runs outside the game's frames (out-of-band queue)", &s.out_of_band_queue));
        ImGui::TextDisabled("(takes effect when the presenter starts again: switch the presentation off and on)");
        changed(ImGui::Checkbox("NVIDIA low-latency queue for the presenter (driver hint)", &s.present_low_latency_queue));
        if (ImGui::SliderInt("Frames queued ahead", &s.present_queued_frames, 1, 3, "%d", 0)) {
            s.present_queued_frames = std::clamp(s.present_queued_frames, 1, 3);
            changed(true);
        }
        ImGui::TextDisabled("(1: lowest latency. 2-3: the presenter keeps up with the display when the game keeps the GPU busy; each one\n"
                            "shows the game's new frames one refresh later. Both take effect at once.)");
    }

    if (ImGui::CollapsingHeader("Camera", 0)) {
        changed(ImGui::Checkbox("Measure the sensitivity from the game's camera", &s.sens_auto));
        if (s.sens_auto) {
            ImGui::TextWrapped("Measured from the game's camera as you turn with the mouse. Saved for the next start.");
        } else {
            changed(ImGui::DragFloat("Yaw degrees per mouse count", &s.sens_yaw, 0.0001f, 0.0001f, 1.0f, "%.5f", 0));
            changed(ImGui::DragFloat("Pitch degrees per mouse count", &s.sens_pitch, 0.0001f, 0.0001f, 1.0f, "%.5f", 0));
            changed(ImGui::Checkbox("Inverted mouse Y", &s.invert_y));
            if (ImGui::Button(st.calibrating ? "Finish calibration" : "Calibrate (360 degree turn)")) g_warp.toggle_calibration();
            ImGui::SameLine();
            ImGui::TextDisabled("(or %s)", key_name(s.calibrate_key));
            if (st.calibrating) {
                ImGui::SameLine();
                ImGui::Text("%lld counts so far", static_cast<long long>(st.calibration_counts));
            }
            if (st.calibration_result[0]) ImGui::TextWrapped("%s", st.calibration_result);
        }
        changed(ImGui::Checkbox("Between frames, follow the game's camera (gamepad, keys, movement)", &s.follow_game_camera));
        if (!s.follow_game_camera) ImGui::TextDisabled("(off: the view turns with the mouse only, around the estimated pivot)");
        ImGui::BeginDisabled(!s.follow_game_camera);
        changed(ImGui::Checkbox("  ...and its movement (warp for movement)", &s.warp_movement));
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Follows walking and running in first person. For third person, also enable\n"
                              "Smooth background motion as you move on the main panel.");
        if (s.follow_game_camera && !s.warp_movement)
            ImGui::TextDisabled("(off: turning only; a third-person camera orbits the estimated pivot)");
        changed(ImGui::Checkbox("Field of view from the game", &s.auto_fov));
        ImGui::BeginDisabled(s.auto_fov && st.camera_match);
        changed(ImGui::SliderFloat("Field of view", &s.fov, 30.0f, 150.0f, "%.1f deg", 0));
        changed(ImGui::Checkbox("Field of view is horizontal", &s.fov_horizontal));
        ImGui::EndDisabled();
        if (s.auto_fov && st.camera_match) ImGui::TextDisabled("(the game's field of view is used: %.1f deg vertically)", st.vfov_deg);
        changed(ImGui::SliderFloat("Largest correction", &s.max_angle, 1.0f, 45.0f, "%.0f deg", 0));
        changed(ImGui::Checkbox("Use the game's depth (parallax, needs Streamline)", &s.use_depth));
        {
            const char* pivots[] = {"Estimated from the game's camera", "Off: turn around the camera (first person)", "Manual distance"};
            changed(ImGui::Combo("Third-person pivot", &s.pivot_mode, pivots, 3, -1));
            if (s.pivot_mode == 2)
                changed(ImGui::DragFloat("Pivot distance (game units)", &s.pivot_distance, 0.01f, 0.0f, 1000.0f, "%.2f", 0));
            int samples = 0;
            const float estimate = camera::pivot_estimate(&samples);
            ImGui::TextDisabled("Estimate from the game's camera: %.2f units (%d turns measured)", estimate, samples);
            ImGui::TextWrapped("A third-person camera turns around the character: with the game's depth the character stays in place while "
                               "the background turns.");
        }
        changed(ImGui::Checkbox("Use Reflex markers for the frame's mouse position", &s.use_markers));
        changed(ImGui::SliderInt("Otherwise: input read this many frames ago", &s.presents_ago, 0, 4, "%d", 0));
    }

    if (ImGui::CollapsingHeader("HUD and weapon", 0)) {
        changed(ImGui::Checkbox("Keep the HUD in place", &s.hud_enable));
        ImGui::BeginDisabled(!s.hud_enable);
        changed(ImGui::Checkbox("HUD-less picture from Streamline", &s.hud_streamline));
        changed(ImGui::Checkbox("Copy the picture before the HUD is drawn", &s.hud_patterns));
        ImGui::SetItemTooltip("With Frame Generation, leave both HUD sources on to detect UI draws before interpolation.");
        changed(ImGui::SliderFloat("HUD colour difference", &s.hud_threshold, 0.005f, 0.2f, "%.3f", 0));
        changed(ImGui::SliderInt("HUD border (pixels)", &s.hud_dilate, 0, 4, "%d", 0));
        changed(ImGui::SliderFloat("Largest HUD share of the screen", &s.hud_max_coverage, 0.05f, 1.0f, "%.2f", 0));
        ImGui::EndDisabled();
        changed(ImGui::Checkbox("Keep the first-person weapon in place (depth from DLSS)", &s.weapon_mask));
        ImGui::BeginDisabled(!s.weapon_mask);
        changed(ImGui::SliderFloat("Weapon depth", &s.weapon_depth, 0.001f, 1.0f, "%.3f", 0));
        ImGui::EndDisabled();
        changed(ImGui::Checkbox("Pause while a mouse cursor is visible", &s.skip_when_cursor));
        changed(ImGui::Checkbox("Pause while the game's camera does not turn with the mouse (menus, cutscenes)",
                                &s.skip_when_camera_still));
        changed(ImGui::Checkbox("Pause in frames without DLSS", &s.skip_when_no_dlss));
    }

    if (ImGui::CollapsingHeader("Debug", 0)) {
        const char* views[] = {"Off", "Tint the HUD (magenta)", "Tint the character or weapon mask (green)"};
        ImGui::Combo("Show", &s.debug_view, views, 3, -1);
        ImGui::SliderFloat("Test turn", &s.test_yaw, -10.0f, 10.0f, "%.1f deg", 0);
        ImGui::TextWrapped("The test turn is added to every frame (also while the overlay is open) to check the warp and the HUD handling. "
                           "It is not saved.");
        const hud::Status hs = hud::status();
        if (ImGui::Button("Trace two frames to ReShade.log")) hud::request_trace();
        ImGui::SameLine();
        if (hs.tracing)
            ImGui::Text("tracing...");
        else if (hs.trace_lines)
            ImGui::Text("last trace: %llu lines", static_cast<unsigned long long>(hs.trace_lines));
        else
            ImGui::TextDisabled("(or %s in the game)", key_name(s.trace_key));
        ImGui::TextWrapped("The trace lists what the game does with screen-sized textures (draws, compute, copies), to find where its HUD "
                           "is drawn when the HUD is not kept in place.");
    }
    ImGui::Unindent();

    if (g_settings_dirty && ms_since(g_settings_changed_qpc) > 500.0) {
        save_settings();
        g_settings_dirty = false;
    }
}

}  // namespace
}  // namespace r2w

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    using namespace r2w;
    switch (reason) {
        case DLL_PROCESS_ATTACH:
            g_module = module;
            if (!reshade::register_addon(module)) return FALSE;
            reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
            reshade::register_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
            reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::register_event<reshade::addon_event::init_command_list>(on_init_command_list);
            reshade::register_event<reshade::addon_event::present>(on_present);
            reshade::register_event<reshade::addon_event::reshade_present>(on_reshade_present);
            hud::register_events();
            reshade::register_overlay(nullptr, &draw_overlay);
            break;
        case DLL_PROCESS_DETACH:
            if (reserved) break;  // the process is ending
            reshade::unregister_overlay(nullptr, &draw_overlay);
            hud::unregister_events();
            reshade::unregister_event<reshade::addon_event::reshade_present>(on_reshade_present);
            reshade::unregister_event<reshade::addon_event::present>(on_present);
            reshade::unregister_event<reshade::addon_event::init_command_list>(on_init_command_list);
            reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
            reshade::unregister_event<reshade::addon_event::destroy_swapchain>(on_destroy_swapchain);
            reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
            reshade::unregister_addon(module);
            hooks::shutdown();
            g_input.stop();
            break;
        default:
            break;
    }
    return TRUE;
}
