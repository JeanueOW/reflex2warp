#pragma once
// User settings, stored in Reflex2Warp.ini next to the add-on (read from the game's ReShade.ini [Reflex2Warp]
// when that file does not exist yet, as earlier versions saved them there).
#include <string>

namespace r2w {

struct Settings {
    bool enabled = true;
    int toggle_key = 0x77;     // VK_F8: Frame Warp on/off
    int calibrate_key = 0x78;  // VK_F9: start / finish the 360 degree turn calibration
    int trace_key = 0x79;      // VK_F10: write one frame's drawing steps to ReShade.log (HUD diagnostics)

    // How warped frames are shown.
    int present_mode = 1;      // 1: own presentation in an overlay; 0: in the game's frames
    int present_fps_cap = 0;   // 0: display refresh; positive: manual submissions per second, even above refresh
    float draw_ahead = 0.70f;
    bool draw_vertical = false;
    bool show_evenly = true;  // Frame Generation in the game's frames: every picture a fixed time after its hand-over
    int fg_multiplier = 0;    // Frame Generation: pictures shown for each one the game draws, 2-6 (0: as the game asks)
    int ahead_more = 0x21, ahead_less = 0x22;  // Page Up / Page Down
    // Without FG, own presentation buffers matched mouse turns by at most 8.3 ms at 0.
    // At 1, use live counts and allow corrections up to max_angle.
    float latency_reduction = 0.0f;
    bool out_of_band_queue = true;  // tell NVIDIA's driver the presenter's queue runs outside the game's frames
    // Own presentation: create the presenter's queue after NVIDIA's low-latency queue hint (a driver call made for
    // DLSS Frame Generation's queues), so that its short frames get through while the game keeps the GPU busy.
    bool present_low_latency_queue = true;
    // Own presentation with FG: target queue limit (1-3). Without FG the presenter uses 1.
    int present_queued_frames = 2;
    // Both presentation modes: while the mouse rests, turns follow the game's own camera
    // (Streamline constants): a gamepad, keys, or the game turning the camera itself.
    // With Frame Generation in the game's frames, only an XInput stick is followed; otherwise the picture is shown as drawn.
    bool follow_game_camera = true;
    bool ue4_camera = true; // UE4 view uniforms only when there is no native camera
    // ...its position too (warp for movement). Off: turning only, a third-person camera orbiting the estimated pivot.
    bool warp_movement = true;
    // ...a third-person camera's position as well. Off: a third-person camera only turns around its character between
    // the game's pictures. The character moves with the camera, and a warp for the camera's movement would treat it as
    // scenery: it would slide back between pictures and jump forward with each new one.
    bool warp_movement_third_person = false;
    // Protect the character during turns as well as movement, when a third-person pivot and depth are available.
    bool protect_character = true;

    // Camera model: how far the game's camera turns per raw mouse count.
    bool sens_auto = true;      // measured from the game's camera (Streamline constants); the values below are then
                                // the last measurement, kept for the next start
    float sens_yaw = 0.022f;    // degrees per count
    float sens_pitch = 0.022f;  // degrees per count
    bool invert_y = false;
    bool auto_fov = true;  // use the game's projection when it sends Streamline constants
    float fov = 90.0f;     // degrees
    bool fov_horizontal = true;
    float max_angle = 20.0f;  // degrees; larger predicted turns are clamped

    // Depth and third-person cameras (need the game's Streamline camera constants).
    bool use_depth = true;        // warp with the game's depth (parallax), not as if everything were far away
    int pivot_mode = 0;           // 0: estimated from the game's camera (see pivot_mode()); 1: off (first person, turn around the camera); 2: manual
    float pivot_distance = 3.0f;  // manual: the camera turns around a point this far in front of it (game units)

    // Which mouse position the finished frame was rendered with.
    bool use_markers = true;  // NVIDIA Reflex latency markers (simulation start / input sample), when the game sends them
    int presents_ago = 1;     // without markers: the frame read its input this many presents ago

    // When not to warp.
    bool skip_when_cursor = true;   // a visible mouse cursor means a menu: the mouse does not turn the camera
    bool skip_when_no_dlss = false; // only warp frames in which DLSS ran

    // HUD handling.
    bool hud_enable = true;
    bool hud_streamline = true;  // the HUD-less picture the game hands to Streamline (frame generation integrations)
    bool hud_repair = true;      // DLSS-G reads a copy of the game's UI mask with the opacity that the mask lost
    bool hud_patterns = true;    // a copy of the picture taken right before the game draws its HUD
    float hud_threshold = 0.03f; // colour difference that counts as HUD
    int hud_dilate = 1;          // pixels added around the HUD
    float hud_max_coverage = 0.40f;  // a "HUD" covering more of the screen than this is not trusted

    // First-person weapon / hands: kept where they are (depth from DLSS).
    bool weapon_mask = false;
    float weapon_depth = 0.10f;  // raw depth threshold (reversed-Z: nearer than this = weapon)

    // DLSS Frame Generation: every picture it shows is warped, the ones it makes from cameras between the game's
    // frames (off: Frame Warp pauses while it runs).
    bool fg_support = true;

    // Artefacts.
    // Fix the camera at recording time for small turns with little parallax.
    // 0 off, 1 only when history covers the target, 2 also allow live or predicted views.
    int clean_warp = 1;
    float edge_blur = 0.0f;      // directional edge filter (0 keeps native Latewarp output)
    bool game_smoothing_off = true;  // Atomic Heart: turn off the game's mouse smoothing in its config (no control in the panel)
    float near_exclude = 0.75f;  // first-person cameras: nearer than this (game units, usually metres) is not warped (0 off)

    // Debugging.
    int debug_view = 0;      // 0 off, 1 HUD coverage, 2 no-warp mask
    float test_yaw = 0.0f;   // degrees added to every warp (to see the warp and the HUD handling work)
    bool view_trace = false; // each picture's view, in Reflex2Warp_views0.csv to _views3.csv (no control in the panel)
};

extern Settings g_settings;
// Turns off Atomic Heart's mouse smoothing in its config `folder` (ends in a backslash). The game reads the files as it
// starts, so this counts from its next start. True if smoothing was still on.
bool stop_mouse_smoothing(const std::wstring& folder);
void load_settings();
void save_settings();

// The running game is known to be first person (by its executable, set by load_settings). Its camera sits on a neck
// that sways and walks, which the automatic estimate can take for a third-person orbit.
extern bool g_first_person_game;
// The third-person pivot setting in effect: automatic means first person in such a game.
inline int pivot_mode(const Settings& s) { return s.pivot_mode == 0 && g_first_person_game ? 1 : s.pivot_mode; }

// Third-person character protection is on (it needs the game's depth; the first-person weapon mask replaces it).
inline bool character_protection(const Settings& s) { return s.protect_character && s.use_depth && !s.weapon_mask; }

}  // namespace r2w
