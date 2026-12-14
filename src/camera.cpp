#include "camera.h"
#include "hooks.h"
#include "input_client.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>

namespace r2w::camera {

namespace {

constexpr int kFrames = 16;   // recent frames' cameras
constexpr int kSteps = 64;    // recent frame-to-frame turns
constexpr int kPivots = 25;   // recent pivot measurements (their median is the estimate)
constexpr int kRatios = 31;   // recent sensitivity measurements (their median is the estimate)
constexpr int kMouse = 2048;  // mouse history: about two seconds at the late-latch thread's 1 kHz
constexpr double kDegrees = 57.29577951308232;
constexpr float kCut = 0.4f;  // radians: a larger change between two frames is a camera cut, not a turn

struct Step {
    int64_t qpc = 0;
    double counts = 0.0;   // how far the mouse moved since the previous frame (counts)
    double degrees = 0.0;  // how far the camera turned since the previous frame
};

// A stretch of consecutive frames in which the camera followed the mouse: its turn per count is one
// sensitivity measurement (a few frames long, so that a camera that eases after the mouse still counts).
struct Stretch {
    int frames = 0;
    int64_t start = 0;
    double yaw = 0.0, pitch = 0.0;  // degrees (yaw to the right, pitch up)
    double dx = 0.0, dy = 0.0;      // mouse counts (right, down)
};

struct Ratios {
    float v[kRatios] = {};
    int n = 0, next = 0;
};

std::mutex g_mutex;  // everything below that is not atomic
FrameCam g_frames[kFrames];
int g_next = 0;
FrameCam g_prev;
int64_t g_prev_x = 0, g_prev_y = 0;
bool g_prev_marker = false;
Step g_steps[kSteps];
int g_step_next = 0;
float g_pivots[kPivots] = {};
int g_pivot_count = 0, g_pivot_next = 0;
Stretch g_stretch;
Ratios g_yaw_ratios, g_pitch_ratios;

std::atomic<int64_t> g_last_qpc{0};
std::atomic<int> g_follow{-1};
std::atomic<float> g_pivot{0.0f};
std::atomic<int> g_pivot_samples{0};
std::atomic<float> g_sens_yaw{0.0f}, g_sens_pitch{0.0f};
std::atomic<int> g_sens_yaw_n{0}, g_sens_pitch_n{0};

struct MouseSample {
    int64_t qpc = 0, x = 0, y = 0;
};
std::mutex g_mouse_mutex;
MouseSample g_mouse[kMouse];
int g_mouse_next = 0, g_mouse_n = 0;

// Did the camera turn while the mouse moved? The mouse counts of the last 80 ms are left out of the
// "no" test: the camera of a frame shows input read some time before the frame's constants arrive.
void judge(int64_t now) {
    const int64_t f = qpc_freq();
    const int64_t window = f * 450 / 1000, lag = f * 80 / 1000;
    double counts_all = 0.0, counts_settled = 0.0, degrees = 0.0;
    for (const Step& s : g_steps) {
        if (!s.qpc || s.qpc > now || now - s.qpc > window) continue;
        counts_all += s.counts;
        degrees += s.degrees;
        if (now - s.qpc >= lag) counts_settled += s.counts;
    }
    // The sensitivity only scales the test (a badly calibrated one must not stop the warp).
    float yaw = 0.0f, pitch = 0.0f;
    sensitivity(yaw, pitch);
    const double sens = std::clamp(double(std::max(std::fabs(yaw), std::fabs(pitch))), 0.0005, 2.0);
    const double expected = counts_settled * sens;
    int follow = g_follow.load();
    if (counts_settled >= 8.0 && expected >= 1.5 && degrees < 0.03 + 0.05 * expected)
        follow = 0;
    else if (counts_all >= 5.0 && degrees >= 0.25)
        follow = 1;
    else if (counts_all < 2.0 && degrees >= 0.5)
        follow = 1;  // it turns while the mouse rests (a gamepad): the game is not in a menu
    g_follow = follow;
}

void push_ratio(Ratios& r, float v, std::atomic<float>& median, std::atomic<int>& count) {
    r.v[r.next] = v;
    r.next = (r.next + 1) % kRatios;
    r.n = std::min(r.n + 1, kRatios);
    float sorted[kRatios];
    std::copy(r.v, r.v + r.n, sorted);
    std::nth_element(sorted, sorted + r.n / 2, sorted + r.n);
    median = sorted[r.n / 2];
    count = r.n;
}

// Sensitivity: while the camera turns right by an angle, its forward vector moves along its right vector by
// the angle times cos(pitch); while it looks up, along its up vector by the angle.
void measure(const FrameCam& a, const FrameCam& b, const double dF[3], int64_t dx, int64_t dy) {
    Stretch& s = g_stretch;
    if (g_follow.load() != 1) {
        s = Stretch{};
        return;
    }
    double along_right = 0.0, along_up = 0.0;
    for (int i = 0; i < 3; ++i) {
        along_right += dF[i] * double(a.right[i]);
        along_up += dF[i] * double(a.up[i]);
    }
    if (!s.frames) s.start = a.qpc;
    ++s.frames;
    s.yaw += along_right / std::max(0.2, std::cos(double(a.pitch))) * kDegrees;
    s.pitch += along_up * kDegrees;
    s.dx += double(dx);
    s.dy += double(dy);
    if (s.frames < 6 || qpc_ms(b.qpc - s.start) < 40.0) return;
    if (std::fabs(s.dx) >= 30.0 && std::fabs(s.yaw) >= 0.1) {
        const double r = s.yaw / s.dx;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_yaw_ratios, float(r), g_sens_yaw, g_sens_yaw_n);
    }
    if (std::fabs(s.dy) >= 30.0 && std::fabs(s.pitch) >= 0.1) {
        const double r = s.pitch / s.dy;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_pitch_ratios, float(r), g_sens_pitch, g_sens_pitch_n);
    }
    s = Stretch{};
}

void step(const FrameCam& a, const FrameCam& b, int64_t dx, int64_t dy, bool aligned) {
    double dF[3], n2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dF[i] = double(b.fwd[i]) - double(a.fwd[i]);
        n2 += dF[i] * dF[i];
    }
    const double chord = std::sqrt(n2);
    const double degrees = 2.0 * std::asin(std::min(1.0, chord * 0.5)) * kDegrees;
    const double counts = std::sqrt(double(dx) * double(dx) + double(dy) * double(dy));
    Step& s = g_steps[g_step_next];
    g_step_next = (g_step_next + 1) % kSteps;
    s.qpc = b.qpc;
    s.counts = counts;
    s.degrees = degrees;
    judge(b.qpc);
    if (aligned) measure(a, b, dF, dx, dy);

    // Pivot: while an orbiting camera turns, pos + D * fwd (the point it turns around) stays where it is,
    // so pos_a - pos_b = D * (fwd_b - fwd_a). Any turn counts (the mouse's, a gamepad's); one made while the
    // camera also moved another way (the character walks) does not fit and is left out below.
    if (!a.position_ok || !b.position_ok || degrees < 0.3 || degrees > 30.0) return;
    double dC[3], dCdF = 0.0, c2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dC[i] = double(b.pos[i]) - double(a.pos[i]);
        dCdF += dC[i] * dF[i];
        c2 += dC[i] * dC[i];
    }
    double D = -dCdF / n2;
    double r2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        const double r = dC[i] + D * dF[i];
        r2 += r * r;
    }
    const double dc = std::sqrt(c2);
    if (!std::isfinite(D) || std::sqrt(r2) > 0.3 * dc + 1e-5 * (1.0 + std::fabs(D))) return;  // moved another way too
    if (D < 0.0) {
        if (-D * chord > 0.3 * dc + 1e-5) return;  // not a turn around a point in front
        D = 0.0;
    }
    if (D > 1e5) return;
    g_pivots[g_pivot_next] = float(D);
    g_pivot_next = (g_pivot_next + 1) % kPivots;
    g_pivot_count = std::min(g_pivot_count + 1, kPivots);
    float sorted[kPivots];
    std::copy(g_pivots, g_pivots + g_pivot_count, sorted);
    std::nth_element(sorted, sorted + g_pivot_count / 2, sorted + g_pivot_count);
    g_pivot = sorted[g_pivot_count / 2];
    g_pivot_samples = g_pivot_count;
}

}  // namespace

void on_constants(const FrameCam& c) {
    // The mouse position this frame was rendered with: read at its Reflex simulation-start (or input-sample)
    // marker when the game sends them, else now.
    int64_t x = 0, y = 0, marker_qpc = 0;
    const bool marker = c.has_index && g_settings.use_markers && hooks::frame_ref(c.index, x, y, marker_qpc);
    if (!marker) g_input.read(x, y);
    std::lock_guard<std::mutex> lock(g_mutex);
    g_last_qpc = c.qpc;
    // A repeated call for the same frame replaces its entry.
    int slot = -1;
    if (c.has_index)
        for (int i = 0; i < kFrames && slot < 0; ++i)
            if (g_frames[i].valid && g_frames[i].has_index && g_frames[i].index == c.index) slot = i;
    if (slot < 0) {
        slot = g_next;
        g_next = (g_next + 1) % kFrames;
    }
    g_frames[slot] = c;
    g_frames[slot].valid = true;
    g_frames[slot].input_qpc = marker ? marker_qpc : c.qpc;

    if (!c.orientation_ok) return;
    const bool same_frame = g_prev.valid && (c.has_index && g_prev.has_index ? c.index == g_prev.index : qpc_ms(c.qpc - g_prev.qpc) < 1.0);
    if (same_frame) return;
    if (g_prev.valid) step(g_prev, c, x - g_prev_x, y - g_prev_y, marker == g_prev_marker);
    g_prev = c;
    g_prev.valid = true;
    g_prev_x = x;
    g_prev_y = y;
    g_prev_marker = marker;
}

int find(bool by_index, uint32_t index, FrameCam& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (by_index)
        for (const FrameCam& f : g_frames)
            if (f.valid && f.has_index && f.index == index) {
                out = f;
                return 2;
            }
    const FrameCam* newest = nullptr;
    for (const FrameCam& f : g_frames)
        if (f.valid && (!newest || f.qpc > newest->qpc)) newest = &f;
    if (!newest || ms_since(newest->qpc) > 500.0) return 0;
    out = *newest;
    return 1;
}

float pivot_estimate(int* samples) {
    if (samples) *samples = g_pivot_samples.load();
    return g_pivot.load();
}

int follows_mouse() {
    if (ms_since(g_last_qpc.load()) > 500.0) return -1;
    return g_follow.load();
}

Sensitivity measured() {
    Sensitivity s;
    s.yaw_samples = g_sens_yaw_n.load();
    s.pitch_samples = g_sens_pitch_n.load();
    s.yaw_ok = s.yaw_samples >= 5;
    s.pitch_ok = s.pitch_samples >= 5;
    s.yaw = g_sens_yaw.load();
    s.pitch = g_sens_pitch.load();
    return s;
}

void sensitivity(float& yaw, float& pitch, const char** source) {
    const Settings& st = g_settings;
    const float manual_pitch = st.sens_pitch * (st.invert_y ? 1.0f : -1.0f);
    if (!st.sens_auto) {
        yaw = st.sens_yaw;
        pitch = manual_pitch;
        if (source) *source = "set by hand";
        return;
    }
    const Sensitivity m = measured();
    // Mouse to the right turns right in every game; only the vertical direction varies.
    yaw = m.yaw_ok ? std::fabs(m.yaw) : st.sens_yaw;
    if (m.pitch_ok)
        pitch = m.pitch;
    else if (m.yaw_ok)
        pitch = yaw * (st.invert_y ? 1.0f : -1.0f);  // until measured: as fast as yaw
    else
        pitch = manual_pitch;
    if (source)
        *source = m.yaw_ok && m.pitch_ok ? "measured from the game's camera"
                  : m.yaw_ok             ? "measured (vertical: assumed as horizontal until measured)"
                                         : "saved value (turn the camera with the mouse to measure it)";
}

namespace {

float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

struct Sample {
    int64_t t;
    float fwd[3];
    float pitch;
    bool pos_ok;
    float pos[3];
};

// A frame camera's turn and movement from `base`: the yaw on the horizontal plane against the base camera's
// forward and right vectors; the movement along its horizontal right, the world's up and its horizontal forward.
struct Rel {
    float yaw = 0.0f, pitch = 0.0f, move[3] = {};
};

Rel relative(const Pose& base, const Sample& s, float flip, bool moves) {
    Rel r;
    float h[3], hb[3], rb[3];
    for (int i = 0; i < 3; ++i) {
        h[i] = s.fwd[i];
        hb[i] = base.fwd[i];
        rb[i] = base.right[i];
    }
    h[base.axis] = hb[base.axis] = rb[base.axis] = 0.0f;
    const float nb = std::sqrt(dot3(hb, hb)), nr = std::sqrt(dot3(rb, rb));
    if (nb < 1e-3f || nr < 1e-3f) return r;  // looking straight up or down
    for (int i = 0; i < 3; ++i) {
        hb[i] /= nb;
        rb[i] /= nr;
    }
    r.yaw = std::atan2(dot3(h, rb), dot3(h, hb)) * flip;
    r.pitch = s.pitch - base.pitch;
    if (moves && s.pos_ok) {
        const float d[3] = {s.pos[0] - base.pos[0], s.pos[1] - base.pos[1], s.pos[2] - base.pos[2]};
        r.move[0] = dot3(d, rb) * flip;
        r.move[1] = d[base.axis] * base.up_side;
        r.move[2] = dot3(d, hb);
    }
    return r;
}

}  // namespace

Pose pose_of(const FrameCam& c) {
    Pose o;
    if (!c.valid || !c.orientation_ok || !c.input_qpc) return o;
    o.ok = true;
    o.axis = c.up_axis;
    o.up_side = c.up[c.up_axis] < 0.0f ? -1.0f : 1.0f;
    std::memcpy(o.fwd, c.fwd, sizeof(o.fwd));
    std::memcpy(o.right, c.right, sizeof(o.right));
    o.pitch = c.pitch;
    o.pos_ok = c.position_ok;
    std::memcpy(o.pos, c.pos, sizeof(o.pos));
    o.scale = c.depth_ok ? c.near_dist : 0.0f;
    o.t = c.input_qpc;
    return o;
}

bool continuous(const Pose& a, const Pose& b) {
    if (!a.ok || !b.ok || a.axis != b.axis || a.up_side != b.up_side || b.t <= a.t) return false;
    if (dot3(a.fwd, b.fwd) < 0.92f || dot3(a.right, b.right) < 0.92f) return false;
    if (a.pos_ok && b.pos_ok && b.scale > 0.0f) {
        const float dx = b.pos[0] - a.pos[0], dy = b.pos[1] - a.pos[1], dz = b.pos[2] - a.pos[2];
        const float limit = 50.0f * b.scale;
        if (dx * dx + dy * dy + dz * dz > limit * limit) return false;
    }
    return true;
}

Pose lerp_pose(const Pose& a, const Pose& b, float t) {
    if (!a.ok || !b.ok || a.axis != b.axis || a.up_side != b.up_side) return b;
    const float dot = a.fwd[0] * b.fwd[0] + a.fwd[1] * b.fwd[1] + a.fwd[2] * b.fwd[2];
    if (dot < 0.92f) return b;  // a cut: not interpolated
    const auto unit = [](float v[3]) {
        const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (n > 1e-6f)
            for (int i = 0; i < 3; ++i) v[i] /= n;
    };
    Pose r = b;
    for (int i = 0; i < 3; ++i) {
        r.fwd[i] = a.fwd[i] + (b.fwd[i] - a.fwd[i]) * t;
        r.right[i] = a.right[i] + (b.right[i] - a.right[i]) * t;
    }
    unit(r.fwd);
    const float along = r.right[0] * r.fwd[0] + r.right[1] * r.fwd[1] + r.right[2] * r.fwd[2];
    for (int i = 0; i < 3; ++i) r.right[i] -= r.fwd[i] * along;
    unit(r.right);
    r.pitch = a.pitch + (b.pitch - a.pitch) * t;
    r.pos_ok = a.pos_ok && b.pos_ok;
    if (r.pos_ok)
        for (int i = 0; i < 3; ++i) r.pos[i] = a.pos[i] + (b.pos[i] - a.pos[i]) * t;
    r.t = a.t + int64_t(double(b.t - a.t) * double(t));
    return r;
}

bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, bool in_game) {
    out = Motion{};
    if (!base.ok) return false;
    Sample s[kFrames];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const FrameCam& f : g_frames) {
            if (!f.valid || !f.orientation_ok || !f.input_qpc || f.up_axis != base.axis) continue;
            Sample& e = s[n++];
            e.t = f.input_qpc;
            std::memcpy(e.fwd, f.fwd, sizeof(e.fwd));
            e.pitch = f.pitch;
            e.pos_ok = f.position_ok;
            std::memcpy(e.pos, f.pos, sizeof(e.pos));
        }
    }
    if (!n) return false;
    std::sort(s, s + n, [](const Sample& a, const Sample& b) { return a.t < b.t; });
    // The game's "right" vector should point right; the mouse measurement tells if it does not.
    const float flip = g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0.0f ? -1.0f : 1.0f;
    // Movement needs the size of the game's units (a step or a cut?): its near plane.
    const bool moves = base.pos_ok && base.scale > 0.0f;
    const float jump = 50.0f * base.scale;  // a longer step between two frames is a cut
    Rel r[kFrames];
    for (int i = 0; i < n; ++i) r[i] = relative(base, s[i], flip, moves);
    const auto cut = [&](const Rel& a, const Rel& b) {
        if (std::fabs(b.yaw - a.yaw) > kCut || std::fabs(b.pitch - a.pitch) > kCut) return true;
        if (!moves) return false;
        const float dx = b.move[0] - a.move[0], dy = b.move[1] - a.move[1], dz = b.move[2] - a.move[2];
        return dx * dx + dy * dy + dz * dz > jump * jump;
    };
    const auto set = [&](const Rel& v) {
        out.yaw = v.yaw;
        out.pitch = v.pitch;
        std::memcpy(out.move, v.move, sizeof(out.move));
    };
    int b = 0;
    while (b < n && s[b].t <= qpc) ++b;
    if (in_game) {
        // Even a later camera received while a list is queued must belong to this shot.
        if (qpc < base.t || qpc - base.t > qpc_freq() / 4 || s[0].t > base.t) return false;
        for (int i = 1; i < n && s[i - 1].t < qpc; ++i) {
            if (s[i].t <= base.t) continue;
            if (s[i].t - s[i - 1].t > qpc_freq() / 10 || cut(r[i - 1], r[i])) return false;
        }
    }
    if (b == 0) {  // before every frame kept: the oldest
        set(r[0]);
        out.known = qpc;
        return true;
    }
    if (b < n) {  // between two frames' cameras
        const Rel& a = r[b - 1];
        const Rel& c = r[b];
        const double span = double(s[b].t - s[b - 1].t);
        const float u = span > 0.0 ? float(double(qpc - s[b - 1].t) / span) : 1.0f;
        const bool discontinuous = cut(a, c);
        out.sampled = qpc == s[b - 1].t || (!discontinuous && s[b].t - s[b - 1].t <= qpc_freq() / 10);
        if (discontinuous) {  // not through a cut: the nearer camera
            set(u < 0.5f ? a : c);
        } else {
            out.yaw = a.yaw + (c.yaw - a.yaw) * u;
            out.pitch = a.pitch + (c.pitch - a.pitch) * u;
            for (int i = 0; i < 3; ++i) out.move[i] = a.move[i] + (c.move[i] - a.move[i]) * u;
        }
        out.known = qpc;
        return true;
    }
    // Past the newest frame's camera (the game has not got there yet): its last rate, for a frame at most.
    const Rel& last = r[n - 1];
    set(last);
    out.known = s[n - 1].t;
    out.sampled = qpc == out.known;
    if (n >= 2 && !cut(r[n - 2], last)) {
        const Rel& prev = r[n - 2];
        const int64_t span = s[n - 1].t - s[n - 2].t;
        const int64_t ahead = std::min(std::min(qpc - s[n - 1].t, span), qpc_freq() / 20);
        if (span > 0 && ahead > 0 && (!in_game || span <= qpc_freq() / 10)) {
            const float k = float(double(ahead) / double(span));
            for (int i = 0; i < 3; ++i) out.move[i] += (last.move[i] - prev.move[i]) * k;
            if (continue_turn) {
                out.yaw += (last.yaw - prev.yaw) * k;
                out.pitch += (last.pitch - prev.pitch) * k;
            }
        }
    }
    return true;
}

bool take_sensitivity_update() {
    Settings& st = g_settings;
    if (!st.sens_auto) return false;
    const Sensitivity m = measured();
    bool changed = false;
    if (m.yaw_samples >= 15) {
        const float y = std::fabs(m.yaw);
        if (std::fabs(y - st.sens_yaw) > 0.03f * y) {
            st.sens_yaw = y;
            changed = true;
        }
    }
    if (m.pitch_samples >= 15) {
        const float p = std::fabs(m.pitch);
        if (std::fabs(p - st.sens_pitch) > 0.03f * p || (m.pitch > 0.0f) != st.invert_y) {
            st.sens_pitch = p;
            st.invert_y = m.pitch > 0.0f;
            changed = true;
        }
    }
    return changed;
}

void record_mouse(int64_t qpc, int64_t x, int64_t y) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    if (g_mouse_n && qpc <= g_mouse[(g_mouse_next + kMouse - 1) % kMouse].qpc) return;
    g_mouse[g_mouse_next] = MouseSample{qpc, x, y};
    g_mouse_next = (g_mouse_next + 1) % kMouse;
    g_mouse_n = std::min(g_mouse_n + 1, kMouse);
}

bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    if (sampled) *sampled = false;
    if (!g_mouse_n) return false;
    const int oldest = (g_mouse_next + kMouse - g_mouse_n) % kMouse;
    const MouseSample& last = g_mouse[(g_mouse_next + kMouse - 1) % kMouse];
    const MouseSample& first = g_mouse[oldest];
    if (sampled) *sampled = qpc >= first.qpc && qpc <= last.qpc;
    if (qpc >= last.qpc) {
        x = last.x;
        y = last.y;
        return true;
    }
    if (qpc < first.qpc) {
        x = first.x;
        y = first.y;
        return false;
    }
    int lo = 0, hi = g_mouse_n - 1;  // ages from the oldest sample
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if (g_mouse[(oldest + mid) % kMouse].qpc <= qpc)
            lo = mid;
        else
            hi = mid;
    }
    const MouseSample& a = g_mouse[(oldest + lo) % kMouse];
    const MouseSample& b = g_mouse[(oldest + hi) % kMouse];
    const double t = b.qpc > a.qpc ? double(qpc - a.qpc) / double(b.qpc - a.qpc) : 0.0;
    x = a.x + std::llround(double(b.x - a.x) * t);
    y = a.y + std::llround(double(b.y - a.y) * t);
    return true;
}

}  // namespace r2w::camera
