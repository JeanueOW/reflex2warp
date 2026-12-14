#pragma once
// The game's camera, from the constants it hands to Streamline every frame (slSetConstants):
//  * each frame's projection (field of view, how its depth buffer maps to distance) and orientation,
//    looked up by Streamline frame index when the frame is captured;
//  * whether the camera turns with the mouse at all (it does not in menus that draw their own cursor);
//  * how far in front of the camera it turns around (a third-person camera orbits the character).
#include "common.h"
#include <cstdint>

namespace r2w::camera {

struct FrameCam {
    bool valid = false;
    bool has_index = false;
    uint32_t index = 0;    // Streamline frame index (frame token)
    uint64_t present = 0;  // the add-on's present count when the constants arrived
    int64_t qpc = 0;
    float pos[3] = {}, fwd[3] = {}, up[3] = {}, right[3] = {};
    bool orientation_ok = false;  // fwd/up/right are unit vectors
    bool position_ok = false;
    float vfov = 0.0f, aspect = 0.0f;  // radians; width / height (0: unknown)
    float pitch = 0.0f;                // radians above the world's horizontal plane
    int up_axis = 1;                   // the world's up axis (1: y, 2: z)
    int64_t input_qpc = 0;             // when the frame read its input (its Reflex marker), else when its constants arrived
    // View distance of a depth buffer value d: w = |lin_b / (d - lin_a)|.
    bool depth_ok = false;
    float lin_a = 0.0f, lin_b = 0.0f;
    float near_dist = 0.0f;  // view distance of the near plane
    int inverted = -1;       // the game's depth is reversed (-1 unknown)
    // Compare the game's motion vectors to static scenery projected into the previous frame.
    bool motion_ok = false;
    float clip_to_prev[16] = {}, mv_scale[2] = {};
};

// Hook side (a game thread).
void on_constants(const FrameCam& c);

// The camera of the frame with Streamline index `index` (when `by_index`), else the newest one received
// within the last half second. Returns 2 when the frame's own camera was found, 1 for the newest, 0 for none.
int find(bool by_index, uint32_t index, FrameCam& out);

// How far in front of the camera it turns around, estimated from how its position moved while it turned
// with the mouse (about 0 for a first-person camera). `samples`: how many turns the estimate is based on.
float pivot_estimate(int* samples = nullptr);

// 1: the camera turns with the mouse (or turns while the mouse rests: a gamepad); 0: the mouse moves but the
// camera does not (a menu with the game's own cursor, a cutscene); -1: unknown (no camera data recently).
int follows_mouse();

// How far the game's camera turns per raw mouse count, measured from its orientation in consecutive frames
// against the mouse position each frame read (Reflex markers): the median of recent short stretches of
// turning. Degrees per count, signed: yaw > 0 turns right for mouse movement to the right, pitch < 0 looks
// down for mouse movement down (the usual; > 0: inverted).
struct Sensitivity {
    bool yaw_ok = false, pitch_ok = false;
    float yaw = 0.0f, pitch = 0.0f;
    int yaw_samples = 0, pitch_samples = 0;
};
Sensitivity measured();

// What the warp uses (degrees per count, signed as above): the measured sensitivity when automatic (until
// it is measured: the one saved last time), else the configured one. `source` (optional): a description.
void sensitivity(float& yaw, float& pitch, const char** source = nullptr);

// The measured sensitivity changed enough to be saved (cleared by the call).
bool take_sensitivity_update();

// A frame's camera, to warp its picture to where the game's camera was at another moment.
struct Pose {
    bool ok = false;
    int axis = 1;          // the world's up axis
    float up_side = 1.0f;  // +1: up is that axis' positive direction
    float fwd[3] = {}, right[3] = {};
    float pitch = 0.0f;  // radians above the horizon
    bool pos_ok = false;
    float pos[3] = {};
    float scale = 0.0f;  // its near-plane distance in game units (0: unknown; the camera's movement is then left out)
    int64_t t = 0;       // the frame's input time (FrameCam::input_qpc)
};
Pose pose_of(const FrameCam& c);

// Whether two consecutive game cameras can describe the same continuous motion.
bool continuous(const Pose& a, const Pose& b);

// A pose part of the way (`t`, 0..1) from `a` to `b`: the camera of a picture DLSS Frame Generation made between two
// of the game's frames. `b` itself across a cut (a turn of about 23 degrees or more) or when `a` is unusable.
Pose lerp_pose(const Pose& a, const Pose& b, float t);

// The game's camera at some moment, relative to a frame's camera.
struct Motion {
    float yaw = 0.0f, pitch = 0.0f;  // radians: to the right, up
    float move[3] = {};              // how far the eye moved: along the frame camera's right, the world's up, its forward
    int64_t known = 0;               // up to this moment it comes from the game's cameras (after it: continued)
    bool sampled = false;            // exact sample or interpolation within one continuous shot
};

// The game's camera at time `qpc` (on the frames' input-time scale) relative to `base`: interpolated between the
// cameras of the frames around that moment (the game usually has computed a few frames past the one on screen).
// Past the newest one, its movement goes on at the last rate for at most a frame (and 50 ms), and so does its
// turn when `continue_turn` (else the turn stays, for the caller to add the mouse's). A cut (a jump between two
// frames) is not interpolated. In the game's frames, reject motion across a cut or a long gap.
bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, bool in_game = false);

// Mouse history: raw counts with the time they were read (the late-latch thread records them), so the
// presenter can aim at where the mouse was a moment ago.
void record_mouse(int64_t qpc, int64_t x, int64_t y);
// A time past the newest sample still returns its counts, with *sampled false.
bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled = nullptr);

}  // namespace r2w::camera
