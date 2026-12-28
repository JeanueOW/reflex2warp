#include "camera.h"
#include "camera_input.h"
#include "hooks.h"
#include "input_client.h"
#include "settings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <vector>
#ifndef VK_W
#include <winuser.h>
#endif

namespace r2w::camera {

namespace {

constexpr int kFrames = 16;   // recent frames' cameras
constexpr int kPivots = 25;   // recent pivot measurements (their median is the estimate)
constexpr int kRatios = 31;   // recent sensitivity measurements (their median is the estimate)
constexpr int kMouse = 2048;  // mouse history: about two seconds at the late-latch thread's 1 kHz
constexpr double kDegrees = 57.29577951308232;
constexpr float kCut = 0.4f;  // radians: a larger change between two frames is a camera cut, not a turn

using input::Step;

// A stretch of consecutive frames in which the camera followed the mouse: its turn per count is one
// sensitivity measurement (a few frames long, so that a camera that eases after the mouse still counts).
struct Stretch {
    int frames = 0;
    int64_t start = 0;
    double yaw = 0.0, pitch = 0.0;  // degrees (yaw to the right, pitch up)
    double dx = 0.0, dy = 0.0;      // mouse counts (right, down)
    double travel_x = 0.0, travel_y = 0.0;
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
// What either read of the counts (hooks::FrameReads) leaves unexplained of the camera's turns, squared, and the turns
// themselves: decaying sums over frame pairs.
double g_read_error[2] = {}, g_read_turns = 0;
int g_read_pairs = 0;
input::FollowState g_response;
input::Easing g_ease_x, g_ease_y;
input::LookLimit g_look;
std::atomic<float> g_look_low{-1.5707963f}, g_look_high{1.5707963f};  // g_look for other threads, in radians
float g_pivots[kPivots] = {};
int g_pivot_count = 0, g_pivot_next = 0;
Stretch g_stretch;
Ratios g_yaw_ratios, g_pitch_ratios;

std::atomic<int64_t> g_last_qpc{0};
std::atomic<int64_t> g_last_input_qpc{0};  // gamepad or movement-key activity only
std::atomic<int64_t> g_last_stick_qpc{0};  // gamepad activity only
std::atomic<int> g_follow{-1};
std::atomic<bool> g_unseen_controller{false};
std::atomic<int64_t> g_controller_poll{0};

// A controller supplies camera motion while the mouse rests (a gamepad). Poll XInput directly so an idle pad
// does not make a scripted cutscene camera look like player input.
bool gamepad_active() {
    struct Pad {
        uint16_t buttons;
        uint8_t lt, rt;
        int16_t lx, ly, rx, ry;
    };
    struct State {
        uint32_t packet;
        Pad pad;
    };
    using GetState = uint32_t(WINAPI*)(uint32_t, State*);
    static const GetState get = [] {
        for (const wchar_t* name : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
            HMODULE m = LoadLibraryW(name);
            if (!m) continue;
            auto fn = reinterpret_cast<GetState>(GetProcAddress(m, "XInputGetState"));
            if (fn) return fn;
        }
        return static_cast<GetState>(nullptr);
    }();
    if (!get) return false;
    // A held stick can keep the same packet number for seconds. Read its value every frame.
    // Avoid querying empty slots at render frequency.
    static int64_t retry[4] = {};
    const int64_t now = qpc_now();
    for (uint32_t i = 0; i < 4; ++i) {
        if (now < retry[i]) continue;
        State s{};
        if (get(i, &s) != 0) {
            retry[i] = now + qpc_freq();
            continue;
        }
        const Pad& p = s.pad;
        if (input::stick_active(p.lx, p.ly, p.rx, p.ry)) return true;
    }
    return false;
}

bool movement_key_active() {
    static const int keys[] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
    for (int k : keys)
        if (GetAsyncKeyState(k) & 0x8000) return true;
    return false;
}
std::atomic<float> g_pivot{0.0f};
std::atomic<int> g_pivot_samples{0};
std::atomic<float> g_sens_yaw{0.0f}, g_sens_pitch{0.0f};
std::atomic<int> g_sens_yaw_n{0}, g_sens_pitch_n{0};

struct MouseSample {
    int64_t qpc = 0, x = 0, y = 0;
    int64_t lx = 0, ly = 0;
    MouseTravel travel;  // cumulative absolute counts, independent of ring wrap
    void advance(int64_t nx, int64_t ny) {
        travel.x += std::fabs(double(nx) - double(x));
        travel.y += std::fabs(double(ny) - double(y));
        x = nx;
        y = ny;
    }
};
std::mutex g_mouse_mutex;
MouseSample g_mouse[kMouse];
int g_mouse_next = 0, g_mouse_n = 0;

void judge(const Step& step, bool direct) {
    const bool stick = gamepad_active(), active = stick || movement_key_active();
    if (active) g_last_input_qpc = qpc_now();
    if (stick) g_last_stick_qpc = qpc_now();
    const bool recent = ms_since(g_last_input_qpc.load()) < 300.0;
    float yaw = 0.0f, pitch = 0.0f;
    sensitivity(yaw, pitch);
    // A few games supply a left-pointing right vector. Match the sign already
    // used to convert their camera motion to screen space in motion_at().
    if (!direct && g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0) yaw = -yaw;
    g_follow = g_response.observe(step, qpc_freq(), yaw, pitch, direct, active, recent);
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
void measure(const FrameCam& a, const FrameCam& b, const Step& step) {
    Stretch& s = g_stretch;
    if (g_follow.load() != 1) {
        s = Stretch{};
        return;
    }
    if (!s.frames) s.start = a.qpc;
    ++s.frames;
    // Compare the turn with the reports that led to it. Summing counts from
    // the wrong side of a reversal can even train the opposite sensitivity.
    const double x = b.ngx ? step.dx : g_response.match.x.counts;
    const double y = b.ngx ? step.dy : g_response.match.y.counts;
    if (b.ngx || x != 0) s.yaw += step.yaw;
    if (b.ngx || y != 0) s.pitch += step.pitch;
    s.dx += x;
    s.dy += y;
    s.travel_x += std::fabs(x);
    s.travel_y += std::fabs(y);
    if (s.frames < 6 || qpc_ms(b.qpc - s.start) < 40.0) return;
    if (std::fabs(s.dx) >= 30.0 && std::fabs(s.yaw) >= 0.1 &&
        (b.ngx || (std::fabs(s.dx) >= 0.8 * s.travel_x && g_response.match.x.score >= 0.85))) {
        const double r = s.yaw / s.dx;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_yaw_ratios, float(r), g_sens_yaw, g_sens_yaw_n);
    }
    if (std::fabs(s.dy) >= 30.0 && std::fabs(s.pitch) >= 0.1 &&
        (b.ngx ? std::fabs(s.pitch) >= 0.15 * std::fabs(s.yaw)
               : (std::fabs(s.dy) >= 0.8 * s.travel_y && g_response.match.y.score >= 0.85))) {
        const double r = s.pitch / s.dy;
        if (std::fabs(r) >= 0.0005 && std::fabs(r) <= 3.0) push_ratio(g_pitch_ratios, float(r), g_sens_pitch, g_sens_pitch_n);
    }
    s = Stretch{};
}

void reset_pivot() {
    g_pivot_count = g_pivot_next = 0;
    g_pivot = 0;
    g_pivot_samples = 0;
}

// An orbit satisfies delta(position) = -radius * delta(forward). The near clip
// plane controls depth precision and need not bear any relation to this radius.
bool fit_pivot(const float a[3], const float b[3], const double dF[3], double n2, float& radius) {
    if (!(n2 > 1e-10)) return false;
    double dc[3], dot = 0.0, c2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dc[i] = double(b[i]) - a[i];
        dot += dc[i] * dF[i];
        c2 += dc[i] * dc[i];
    }
    const double d = std::max(0.0, -dot / n2);
    if (!std::isfinite(d) || d > 1e5) return false;
    double r2 = 0;
    for (int i = 0; i < 3; ++i) {
        const double residual = dc[i] + d * dF[i];
        r2 += residual * residual;
    }
    if (!(std::sqrt(r2) <= 0.3 * std::sqrt(c2) + 1e-5 * (1.0 + d))) return false;
    radius = float(d);
    return true;
}

// Like the third-person camera in reflex2-framewarp-reshade v0.5.0
// (chasmlol, MIT), keep the offset in the camera's own basis. Streamline
// has no native pivot, so only accept a common centre supported by several
// adjacent turns. Never use a presumed screen location of the character.
Pivot fit_offset(const FrameCam& current, const FrameCam& previous) {
    if (current.ngx || !current.has_index || current.reset || !current.position_ok || !current.orientation_ok ||
        !previous.has_index || current.index - previous.index > 2) return {};
    // Each interval supplies three equations:
    //   (basis[i] - basis[i-1]) * pivot = eye[i-1] - eye[i].
    const FrameCam* recent[kFrames]{};
    for (const auto& f : g_frames) {
        const uint32_t age = current.index - f.index;
        if (f.valid && f.has_index && age < kFrames) recent[age] = &f;
    }
    double normal[3][4]{}, travel = 0;
    int turns = 0;
    Pivot retained{};
    const FrameCam* b = &current;
    bool skipped = false;
    for (int j = 1; j < kFrames; ++j) {
        // One missing token is tolerable if the measured interval is short.
        // Never skip a present but invalid pose or a shot boundary.
        if (!recent[j] && !skipped && j + 1 < kFrames) {
            ++j;
            skipped = true;
        }
        const FrameCam* a = recent[j];
        if (!a || a->ngx || !a->position_ok || !a->orientation_ok || b->reset ||
            a->qpc >= b->qpc || b->qpc - a->qpc > sample_gap_limit(a->index + 1 == b->index) ||
            a->up_axis != b->up_axis || a->up[a->up_axis] * b->up[b->up_axis] <= 0 ||
            std::fabs(a->vfov - b->vfov) > 0.08f || std::fabs(b->right[b->up_axis]) > 0.035f ||
            std::fabs(a->right[a->up_axis]) > 0.035f) break;
        double rows[3][4], rotation = 0, step = 0;
        for (int k = 0; k < 3; ++k) {
            double* r = rows[k];
            r[0] = double(b->right[k]) - a->right[k];
            r[1] = double(b->up[k]) - a->up[k];
            r[2] = double(b->fwd[k]) - a->fwd[k];
            r[3] = double(a->pos[k]) - b->pos[k];
            rotation += r[2] * r[2];
            step += r[3] * r[3];
        }
        if (!(rotation < 0.12 && std::isfinite(step))) break;
        // Once the offset is known, a slow pan should not drop it just
        // because the new interval cannot determine all three components.
        if (b == &current && a->pivot.distance > 0) {
            double residual2 = 0;
            for (const auto& row : rows) {
                const double d = row[0] * a->pivot.side + row[1] * a->pivot.up + row[2] * a->pivot.distance - row[3];
                residual2 += d * d;
            }
            const double noise = 0.0005 * a->pivot.distance;
            if (residual2 <= noise * noise + 0.0036 * step) {
                if (!a->pivot.partial) return a->pivot;
                // A second turn axis may now reveal the missing component.
                // Keep the partial estimate until a full fit is supported.
                retained = a->pivot;
            }
        }
        if (rotation < 1e-5) {
            if (step > 1e-6) break;
        } else {
            ++turns;
            travel += step;
            for (const auto& r : rows)
                for (int u = 0; u < 3; ++u)
                    for (int v = 0; v < 4; ++v) normal[u][v] += r[u] * r[v];
        }
        b = a;
    }
    if (turns < 5 || normal[2][2] < 0.0003 || travel < 1e-6) return retained;
    // Eliminate distance first. With yaw alone, height and distance
    // cannot be distinguished. Fit just the observable shoulder offset.
    const auto residual = [&](int i, int j) {
        return normal[i][j] - normal[i][2] * normal[2][j] / normal[2][2];
    };
    const double xx = residual(0, 0), yy = residual(1, 1), xy = residual(0, 1);
    const double x = residual(0, 3), y = residual(1, 3), det = xx * yy - xy * xy;
    const double floor = 0.01 * normal[2][2];
    double side = 0, up = 0;
    const bool full = det > floor * (xx + yy);
    if (full) {
        side = (x * yy - y * xy) / det;
        up = (y * xx - x * xy) / det;
    } else if (retained.distance > 0) return retained;
    else if (xx > floor && yy < floor) side = x / xx;
    else if (yy > floor && xx < floor) up = y / yy;
    else return {};
    const double distance = (normal[2][3] - side * normal[2][0] - up * normal[2][1]) / normal[2][2];
    const double offset = std::hypot(side, up);
    const double error = travel - side * normal[0][3] - up * normal[1][3] - distance * normal[2][3];
    // Allow up to 8% RMS sway, but require the offset to explain at least
    // half the squared error left by a scalar radius.
    const double centred = travel - normal[2][3] * normal[2][3] / normal[2][2];
    if (!(distance >= 0.3 && distance < 1e5 && offset > 0.012 * distance && offset < 0.5 * distance &&
          error <= 0.0064 * travel && error < 0.5 * centred)) return retained;
    return {float(side), float(up), float(distance), !full};
}

const FrameCam* recent(uint32_t index) {
    for (const FrameCam& f : g_frames)
        if (f.valid && f.has_index && f.index == index) return &f;
    return nullptr;
}

// Did the camera of the last two finished frames follow the counts at the start of their simulation or those at its end?
// A game that reads its input in between is one read of motion ahead of the first. With Draw Ahead that difference
// showed as a jump at every change of speed. True when the answer changed.
bool judge_reads(uint32_t index) {
    const FrameCam *a = recent(index - 2), *b = recent(index - 1);
    hooks::FrameReads ra, rb;
    if (!a || !b || a->ngx || b->ngx || !a->orientation_ok || !b->orientation_ok || b->reset || a->up_axis != b->up_axis ||
        !a->input_marker || !b->input_marker || !hooks::frame_reads(a->index, ra) || !hooks::frame_reads(b->index, rb) ||
        !ra.ended || !rb.ended) return false;
    double yaw = 0;
    for (int i = 0; i < 3; ++i) yaw += (double(b->fwd[i]) - a->fwd[i]) * a->right[i];
    yaw = yaw / std::max(0.2, std::cos(double(a->pitch))) * kDegrees;
    if (std::fabs(yaw) < 0.05 || std::fabs(yaw) > kCut * kDegrees) return false;
    float expected = 0, unused = 0;
    sensitivity(expected, unused);
    if (g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0) expected = -expected;  // (see judge)
    const double error[2] = {std::fabs(yaw - expected * double(rb.start.x - ra.start.x)),
                             std::fabs(yaw - expected * double(rb.end.x - ra.end.x))};
    // A scripted camera, a gamepad or a sensitivity not known yet: says nothing about either.
    if (!(std::min(error[0], error[1]) < 0.25 * std::fabs(yaw))) return false;
    constexpr double keep = 0.98;
    for (int i = 0; i < 2; ++i) g_read_error[i] = keep * g_read_error[i] + error[i] * error[i];
    g_read_turns = keep * g_read_turns + yaw * yaw;
    if (++g_read_pairs < 60) return false;
    const bool end = hooks::end_reads();
    const double now = g_read_error[end] / g_read_turns, other = g_read_error[!end] / g_read_turns;
    if (!(other < 0.6 * now && now > 0.01)) return false;
    logf(Log::info, "Input: the camera follows the mouse as read %s the simulation marker (%.1f%% of its turns unexplained, %.1f%% with the other)",
         end ? "at" : "after", 100 * other, 100 * now);
    hooks::use_end_reads(!end);
    g_read_pairs = 0;
    return true;
}

// The counts and lead the newest camera turned by, out of those its frame read.
void drop_behind(FrameCam& f) {
    f.input_x -= std::llround(g_ease_x.behind);
    f.input_y -= std::llround(g_ease_y.behind);
    if (g_ease_x.share > 0) f.input_lead_x = std::llround(g_ease_x.lead);
    if (g_ease_y.share > 0) f.input_lead_y = std::llround(g_ease_y.lead);
}

// What the frame says about how far the game lets the player look.
void note_look(int64_t dx, int64_t dy, double yaw, double pitch, double angle) {
    float per_x, per_y;
    sensitivity(per_x, per_y);
    if (g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0) per_x = -per_x;  // (see judge)
    const double low = g_look.low, high = g_look.high;
    g_look.observe(double(dx) * per_x, yaw, double(dy) * per_y, pitch, angle);
    if (g_look.low == low && g_look.high == high) return;
    g_look_low = float(g_look.low / kDegrees);
    g_look_high = float(g_look.high / kDegrees);
    if (std::fabs(g_look.low - low) > 0.5 || std::fabs(g_look.high - high) > 0.5)
        logf(Log::info, "Input: the game looks down to %.1f and up to %.1f deg (90: no limit seen yet)", g_look.low, g_look.high);
}

// `b` is the camera's entry in g_frames. Its counts become those the camera really turned by.
void step(const FrameCam& a, FrameCam& b, int64_t dx, int64_t dy, bool aligned) {
    double dF[3], n2 = 0.0;
    for (int i = 0; i < 3; ++i) {
        dF[i] = double(b.fwd[i]) - double(a.fwd[i]);
        n2 += dF[i] * dF[i];
    }
    const double chord = std::sqrt(n2);
    const double degrees = 2.0 * std::asin(std::min(1.0, chord * 0.5)) * kDegrees;
    double along_right = 0.0, along_up = 0.0;
    for (int i = 0; i < 3; ++i) {
        along_right += dF[i] * double(a.right[i]);
        along_up += dF[i] * double(a.up[i]);
    }
    const double yaw = along_right / std::max(0.2, std::cos(double(a.pitch))) * kDegrees;
    const double pitch = along_up * kDegrees;
    const int previous_follow = g_follow.load();
    const double behind_x = g_ease_x.behind, behind_y = g_ease_y.behind;
    if (!b.ngx && b.input_marker && aligned) {
        const bool next = previous_follow == 1 && b.has_index && b.index == a.index + 1 && a.up_axis == b.up_axis;
        const double known = g_ease_x.share;
        g_ease_x.observe(double(dx), double(b.input_lead_x), yaw, next);
        g_ease_y.observe(double(dy), double(b.input_lead_y), pitch, next);
        if ((known > 0) != (g_ease_x.share > 0))
            logf(Log::info, "Input: the game %s its camera after the mouse (each frame leaves %.0f%% of the turn for the next)",
                 known > 0 ? "no longer eases" : "eases", 100 * g_ease_x.share);
        if (next) note_look(dx, dy, yaw, pitch, double(b.pitch) * kDegrees);
        drop_behind(b);
    } else {
        g_ease_x.restart();
        g_ease_y.restart();
    }
    const Step sample{b.qpc, double(dx) - (g_ease_x.behind - behind_x), double(dy) - (g_ease_y.behind - behind_y), yaw, pitch, degrees};
    judge(sample, b.ngx);
    if (aligned && a.up_axis == b.up_axis && degrees < kCut * kDegrees) measure(a, b, sample);
    else g_stretch = {};

    // Pivot: while an orbiting camera turns, pos + D * fwd (the point it turns around) stays where it is,
    // so pos_a - pos_b = D * (fwd_b - fwd_a). Any turn counts (the mouse's, a gamepad's); one made while the
    // camera also moved another way (the character walks) does not fit and is left out below.
    if (b.ngx) {
        if (degrees >= kCut * kDegrees || a.up_axis != b.up_axis || b.qpc - a.qpc > qpc_freq() / 10 ||
            (a.vfov > 0 && std::fabs(b.vfov - a.vfov) > 0.2f)) {
            reset_pivot();
            return;
        }
        if (g_follow.load() != 1) return;  // do not learn an orbit from a scripted shot
        if (previous_follow != 1) reset_pivot();
    }
    if (!a.position_ok || !b.position_ok || degrees < 0.3 || degrees > 30.0) return;
    float radius;
    if (!fit_pivot(a.pos, b.pos, dF, n2, radius)) return;
    g_pivots[g_pivot_next] = radius;
    g_pivot_next = (g_pivot_next + 1) % kPivots;
    g_pivot_count = std::min(g_pivot_count + 1, kPivots);
    float sorted[kPivots];
    std::copy(g_pivots, g_pivots + g_pivot_count, sorted);
    std::nth_element(sorted, sorted + g_pivot_count / 2, sorted + g_pivot_count);
    g_pivot = b.ngx && g_pivot_count < 3 ? 0.0f : sorted[g_pivot_count / 2];
    g_pivot_samples = g_pivot_count;
}

void reset_shot() {
    std::fill_n(g_frames, kFrames, FrameCam{});
    g_response = {};
    g_ease_x.restart();
    g_ease_y.restart();
    g_prev = {};
    g_stretch = {};
    g_follow = -1;
    g_last_qpc = 0;
    reset_pivot();
}

}  // namespace

void release_ue4() {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_prev.ue4) reset_shot();
}

void on_constants(const FrameCam& c) {
    // The mouse position this frame was rendered with: read at its Reflex simulation-start (or input-sample)
    // marker when the game sends them, else now.
    int64_t x = 0, y = 0, marker_qpc = 0, lx = 0, ly = 0;
    const bool marker = c.has_index && g_settings.use_markers && hooks::frame_ref(c.index, x, y, marker_qpc, &lx, &ly);
    if (!marker) g_input.read_consumed(x, y, &lx, &ly);
    std::lock_guard<std::mutex> lock(g_mutex);
    if (marker && !(g_prev.valid && g_prev.has_index && g_prev.index == c.index) && judge_reads(c.index)) {
        // The frames on their way get the other read too: no jump between two kinds of counts.
        for (FrameCam& f : g_frames) {
            int64_t qpc;
            if (f.valid && f.has_index && f.input_marker)
                hooks::frame_ref(f.index, f.input_x, f.input_y, qpc, &f.input_lead_x, &f.input_lead_y);
        }
        int64_t qpc;
        if (g_prev.valid && g_prev.input_marker && hooks::frame_ref(g_prev.index, g_prev_x, g_prev_y, qpc)) {
            g_prev.input_x = g_prev_x;
            g_prev.input_y = g_prev_y;
        }
        hooks::frame_ref(c.index, x, y, marker_qpc, &lx, &ly);
        g_stretch = {};
        g_ease_x = g_ease_y = {};  // learned from the other read
    }
    // Don't extrapolate the previous shot through a direct camera's cut or projection change.
    // Filtering the new sample out of motion_at would still leave the old velocity available.
    const bool direct_cut = c.ngx && g_prev.valid && g_prev.ngx && c.orientation_ok &&
        (c.up_axis != g_prev.up_axis || c.up[c.up_axis] * g_prev.up[g_prev.up_axis] < 0 ||
         (g_prev.vfov > 0 && c.vfov > 0 && std::fabs(c.vfov - g_prev.vfov) > 0.2f) ||
         c.fwd[0] * g_prev.fwd[0] + c.fwd[1] * g_prev.fwd[1] + c.fwd[2] * g_prev.fwd[2] < std::cos(kCut));
    if (g_prev.valid && (direct_cut || c.reset || c.ngx != g_prev.ngx || c.ue4 != g_prev.ue4 ||
                        c.qpc - g_prev.qpc > qpc_freq() / 2)) {
        reset_shot();
    }
    g_last_qpc = c.qpc;
    // A repeated call for the same frame replaces its entry.
    int slot = -1;
    if (c.has_index)
        for (int i = 0; i < kFrames && slot < 0; ++i)
            if (g_frames[i].valid && g_frames[i].has_index && g_frames[i].index == c.index) slot = i;
    // A second constants call for the same frame may not repeat the preceding
    // legacy tags. Keep the association, but never renew the resource's lifetime.
    const uint64_t prior_batch = slot >= 0 && !c.ngx && !c.reset && c.orientation_ok &&
        g_frames[slot].orientation_ok && c.qpc >= g_frames[slot].qpc && c.qpc - g_frames[slot].qpc <= qpc_freq() / 250
        ? g_frames[slot].tag_batch : 0;
    if (slot < 0) {
        slot = g_next;
        g_next = (g_next + 1) % kFrames;
    }
    g_frames[slot] = c;
    g_frames[slot].pivot = {};
    if (!c.tag_batch) g_frames[slot].tag_batch = prior_batch;
    if (c.ngx)
        g_frames[slot].shot = g_prev.valid && c.qpc - g_prev.qpc <= qpc_freq() / 10 ? g_prev.shot : c.qpc;
    g_frames[slot].valid = true;
    g_frames[slot].input_qpc = marker ? marker_qpc : c.qpc;
    g_frames[slot].input_lead_x = lx;
    g_frames[slot].input_lead_y = ly;
    g_frames[slot].input_x = x;
    g_frames[slot].input_y = y;
    g_frames[slot].input_marker = marker;

    if (!c.orientation_ok) return;
    const bool same_frame = g_prev.valid && (c.has_index && g_prev.has_index ? c.index == g_prev.index : qpc_ms(c.qpc - g_prev.qpc) < 1.0);
    if (same_frame) {
        // Secondary views can reuse a token. Never transfer a fitted arm
        // to a different view, even if the frame index happens to match.
        bool same = !c.reset && !c.ngx && c.position_ok && c.up_axis == g_prev.up_axis &&
                    std::fabs(c.vfov - g_prev.vfov) < 0.001f;
        for (int i = 0; same && i < 3; ++i)
            same = std::fabs(c.pos[i] - g_prev.pos[i]) <= 0.001f &&
                   std::fabs(c.fwd[i] - g_prev.fwd[i]) < 0.0002f && std::fabs(c.right[i] - g_prev.right[i]) < 0.0002f;
        g_frames[slot].pivot = same ? g_prev.pivot : Pivot{};
        if (marker && !c.ngx) drop_behind(g_frames[slot]);
        return;
    }
    if (g_prev.valid) step(g_prev, g_frames[slot], x - g_prev_x, y - g_prev_y, marker == g_prev_marker);
    g_frames[slot].pivot = g_prev.valid ? fit_offset(g_frames[slot], g_prev) : Pivot{};
    g_prev = g_frames[slot];
    g_prev.valid = true;
    g_prev_x = x;
    g_prev_y = y;
    g_prev_marker = marker;
}

// The optional NGX parameters are a hint, not a new source of frame IDs.
// Repeated matrices (especially a still camera) cannot identify a game frame.
bool note_batch(const float clip_to_prev[16], uint32_t picture, uint32_t generated, int64_t now, uint32_t* index) {
    if (!clip_to_prev || !generated || generated > 7 || !picture || picture > generated) return false;
    bool nonzero = false;
    for (int j = 0; j < 16; ++j) {
        if (!std::isfinite(clip_to_prev[j]) || std::fabs(clip_to_prev[j]) >= 1e20f) return false;
        nonzero |= std::fabs(clip_to_prev[j]) > 1e-5f;
    }
    if (!nonzero) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    FrameCam* match = nullptr;
    for (FrameCam& f : g_frames) {
        if (!f.valid || f.ngx || !f.has_index || !f.clip_ok || !f.orientation_ok ||
            f.qpc > now || now - f.qpc > qpc_freq() / 10) continue;
        bool row = true, col = true;
        for (int j = 0; j < 16 && (row || col); ++j) {
            row &= std::fabs(f.clip_to_prev[j] - clip_to_prev[j]) <= 1e-5f;
            col &= std::fabs(f.clip_to_prev[j] - clip_to_prev[(j % 4) * 4 + j / 4]) <= 1e-5f;
        }
        if (!row && !col) continue;
        if (match) return false;
        match = &f;
    }
    if (!match) return false;
    if (picture == 1 && !match->batch_size) match->batch_size = generated + 1;
    // Ignore a partial sequence. Conflicting reports invalidate the whole hint.
    if (match->batch_size && match->batch_size != generated + 1) match->batch_size = ~0u;
    if (index && match->batch_size == generated + 1) *index = match->index;
    return match->batch_size == generated + 1;
}

void prior_clip(const float report[16], float out[16]) {
    std::memcpy(out, report, 16 * sizeof(float));
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const FrameCam& f : g_frames) {
        if (!f.valid || !f.clip_ok || ms_since(f.qpc) > 100.0) continue;
        bool row = true, col = true;
        for (int j = 0; j < 16; ++j) {
            row &= std::fabs(f.clip_to_prev[j] - report[j]) <= 1e-5f;
            col &= std::fabs(f.clip_to_prev[j] - report[(j % 4) * 4 + j / 4]) <= 1e-5f;
        }
        if (row) return;
        if (col) {
            std::memcpy(out, f.clip_to_prev, 16 * sizeof(float));
            return;
        }
    }
}

uint32_t batch_size(uint32_t index, int64_t now) {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (const FrameCam& f : g_frames)
        if (f.valid && f.has_index && f.index == index && f.batch_size >= 2 && f.batch_size <= 8 &&
            f.qpc <= now && now - f.qpc <= qpc_freq() / 10) return f.batch_size;
    return 0;
}

void clear_batches() {
    std::lock_guard<std::mutex> lock(g_mutex);
    for (FrameCam& f : g_frames) f.batch_size = 0;
}

int find(bool by_index, uint32_t index, FrameCam& out, uint64_t present) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (by_index)
        for (const FrameCam& f : g_frames)
            if (f.valid && f.has_index && f.index == index) {
                out = f;
                return 2;
            }
    const FrameCam* newest = nullptr;
    for (const FrameCam& f : g_frames)
        if (f.valid && (!f.ngx || f.present <= present) && (!newest || f.qpc > newest->qpc)) newest = &f;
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

const char* follow_reason() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_response.reason;
}

void note_input_activity() { g_last_input_qpc = g_last_stick_qpc = qpc_now(); }

bool stick_in_use() { return ms_since(g_last_stick_qpc.load()) < 300.0; }

bool unseen_controller() { return g_unseen_controller.load(); }

// A HID controller that is not XInput (its device name has no "IG_"): the add-on reads XInput pads itself, so this
// one's stick never reaches it and a camera it turns would look scripted. At most every 2 s, from the present path.
void poll_controllers() {
    const int64_t now = qpc_now();
    const int64_t last = g_controller_poll.load();
    if (last && now - last < qpc_freq() * 2) return;
    int64_t claimed = last;
    if (!g_controller_poll.compare_exchange_strong(claimed, now)) return;  // another thread is polling
    UINT count = 0;
    GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST));
    if (!count) return;
    std::vector<RAWINPUTDEVICELIST> devices(count);
    if (GetRawInputDeviceList(devices.data(), &count, sizeof(RAWINPUTDEVICELIST)) == UINT(-1)) return;
    devices.resize(count);
    bool found = false;
    for (const RAWINPUTDEVICELIST& device : devices) {
        if (device.dwType != RIM_TYPEHID) continue;
        RID_DEVICE_INFO info{};
        info.cbSize = sizeof(info);
        UINT bytes = sizeof(info);
        if (GetRawInputDeviceInfoW(device.hDevice, RIDI_DEVICEINFO, &info, &bytes) == UINT(-1)) continue;
        const RID_DEVICE_INFO_HID& hid = info.hid;
        if (info.dwType != RIM_TYPEHID || hid.usUsagePage != 1 ||
            (hid.usUsage != 4 && hid.usUsage != 5 && hid.usUsage != 8))
            continue;
        wchar_t name[512];
        UINT name_bytes = sizeof(name);
        if (GetRawInputDeviceInfoW(device.hDevice, RIDI_DEVICENAME, name, &name_bytes) == UINT(-1)) continue;
        name[511] = L'\0';
        if (!std::wcsstr(name, L"IG_")) {
            found = true;
            break;
        }
    }
    if (found == g_unseen_controller.load()) return;
    g_unseen_controller.store(found);
    logf(Log::info, "%s", found ? "Input: a controller the add-on cannot see is connected"
                                : "Input: the unseen controller is gone");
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

void look_limits(float& low, float& high) {
    low = g_look_low.load();
    high = g_look_high.load();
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

float right_sign(const Pose& base) {
    return !base.ngx && g_sens_yaw_n.load() >= 5 && g_sens_yaw.load() < 0.0f ? -1.0f : 1.0f;
}

// The largest turn (radians) the mouse counts between two frames explain. Within one frame a quick swing at a low frame
// rate, or Draw Ahead changing sides, turns the camera farther than kCut. That is no cut. A camera that eases after the
// mouse can still make up some of the swing before.
float asked_turn(int64_t dx, int64_t dy) {
    if (g_follow.load() != 1) return 0.0f;
    float yaw, pitch;
    sensitivity(yaw, pitch);
    return std::min(1.25f * std::hypot(float(dx) * yaw, float(dy) * pitch) / float(kDegrees), 1.0f);
}

// The angle between the directions of two consecutive frames that is not a cut yet, as its cosine.
float cut_cosine(const Pose& a, const Pose& b) {
    return a.ngx ? 0.92f : std::min(0.92f, std::cos(asked_turn(b.x - a.x, b.y - a.y)));
}

struct Sample {
    int64_t t, x, y;
    uint64_t present;
    uint32_t index;
    bool has_index;
    float fwd[3];
    float right[3], up[3];
    float pitch;
    bool pos_ok;
    float pos[3];
};

// A frame camera's turn and movement from `base`: the yaw on the horizontal plane against the base camera's
// forward and right vectors; the movement along its horizontal right, the world's up and its horizontal forward.
struct Rel {
    float yaw = 0.0f, pitch = 0.0f, move[3] = {};
};

Rel relative(const Pose& base, const Sample& s, float flip, bool moves, float orbit) {
    Rel r;
    float h[3], hb[3], rb[3];
    for (int i = 0; i < 3; ++i) {
        h[i] = s.fwd[i];
        hb[i] = base.fwd[i];
        rb[i] = base.right[i];
    }
    h[base.axis] = hb[base.axis] = rb[base.axis] = 0.0f;
    const float nb = std::sqrt(dot3(hb, hb));
    if (nb < 1e-3f) return r;  // looking straight up or down
    for (float& d : hb) d /= nb;
    // With camera roll, flattening the right vector alone gives even a still frame a yaw.
    const float along = dot3(rb, hb);
    for (int i = 0; i < 3; ++i) rb[i] -= along * hb[i];
    const float nr = std::sqrt(dot3(rb, rb));
    if (nr < 1e-3f) return r;
    for (float& d : rb) d /= nr;
    r.yaw = std::atan2(dot3(h, rb), dot3(h, hb)) * flip;
    r.pitch = s.pitch - base.pitch;
    if (moves && s.pos_ok) {
        // Interpolate the position of the subject, not a chord through its orbit. A turn
        // around a stationary subject must have zero residual shift, even at low frame rates.
        float d[3];
        for (int i = 0; i < 3; ++i) {
            d[i] = (s.pos[i] - base.pos[i]) + orbit * (s.fwd[i] - base.fwd[i]);
            if (orbit > 0 && base.pivot.distance > 0)
                d[i] += base.pivot.side * (s.right[i] - base.right[i]) + base.pivot.up * (s.up[i] - base.up[i]);
        }
        r.move[0] = dot3(d, rb) * flip;
        r.move[1] = d[base.axis] * base.up_side;
        r.move[2] = dot3(d, hb);
    }
    return r;
}

// UE4 views are timed when DLSS runs. That varies by a few milliseconds with the render thread's and the GPU's
// load, while each turn is what the game read at its own, steadier pace (with a frame cap, to well under a
// millisecond). The presenter extrapolates most of a picture's refreshes from the previous interval: 2 ms of
// jitter at 30 fps made the refresh where the next picture appears step 0.4 to 2 times as far as the others.
// The newest frames of one shot (up to 12) are placed on their least-squares line instead, unless one of them
// is more than 4 ms or a quarter of a frame off it: a hitch or a change of pace keeps the measured times.
void regular_times(Sample* s, int n, const Pose& base, int64_t& bt) {
    const int64_t freq = qpc_freq();
    int first = n - 1;
    while (first > 0 && n - first < 12 && s[first].present == s[first - 1].present + base.present_step &&
           s[first].t - s[first - 1].t <= freq / 10)
        --first;
    const int m = n - first;
    int ib = -1;
    for (int i = first; i < n; ++i)
        if (s[i].t == base.t) ib = i;
    if (m < 4 || ib < 0) return;
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    for (int i = first; i < n; ++i) {
        const double x = double(i - first), y = double(s[i].t - s[first].t);
        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
    }
    const double slope = (m * sxy - sx * sy) / (m * sxx - sx * sx), offset = (sy - slope * sx) / m;
    if (!(slope > 0)) return;
    const double tolerance = std::min(0.004 * double(freq), 0.25 * slope);
    int64_t t[kFrames];
    for (int i = first; i < n; ++i) {
        const double y = offset + slope * double(i - first);
        if (std::fabs(double(s[i].t - s[first].t) - y) > tolerance) return;
        t[i] = s[first].t + int64_t(std::llround(y));
    }
    if (first > 0 && t[first] <= s[first - 1].t) return;
    for (int i = first; i < n; ++i) s[i].t = t[i];
    bt = s[ib].t;
}

}  // namespace

Pose pose_of(const FrameCam& c) {
    Pose o;
    if (!c.valid || !c.orientation_ok || !c.input_qpc) return o;
    o.ok = true;
    o.ngx = c.ngx;
    o.has_index = c.has_index;
    o.index = c.index;
    o.axis = c.up_axis;
    o.up_side = c.up[c.up_axis] < 0.0f ? -1.0f : 1.0f;
    std::memcpy(o.fwd, c.fwd, sizeof(o.fwd));
    std::memcpy(o.right, c.right, sizeof(o.right));
    o.pitch = c.pitch;
    o.pos_ok = c.position_ok;
    std::memcpy(o.pos, c.pos, sizeof(o.pos));
    o.scale = c.depth_ok ? c.near_dist : 0.0f;
    o.t = c.input_qpc;
    o.x = c.input_x;
    o.y = c.input_y;
    o.pivot = c.pivot;
    std::memcpy(o.up, c.up, sizeof(o.up));
    o.screen_sign = right_sign(o);
    return o;
}

// A sudden change of shoulder or zoom is not a single camera orbit.
// A missing estimate is not a cut: fall back to the scalar orbit instead.
static bool compatible_pivots(const Pose& a, const Pose& b) {
    const float scale = std::min(a.pivot.distance, b.pivot.distance);
    return scale > 0 && a.screen_sign == b.screen_sign &&
           std::fabs(a.pivot.distance - b.pivot.distance) < 0.15f * scale &&
           std::fabs(a.pivot.side - b.pivot.side) < 0.12f * scale &&
           std::fabs(a.pivot.up - b.pivot.up) < 0.12f * scale;
}

bool continuous(const Pose& a, const Pose& b, float orbit) {
    if (!a.ok || !b.ok || a.ngx != b.ngx || a.axis != b.axis || a.up_side != b.up_side || b.t <= a.t) return false;
    const float least = cut_cosine(a, b);
    if (dot3(a.fwd, b.fwd) < least || dot3(a.right, b.right) < least) return false;
    const bool offset = orbit > 0 && a.pivot.distance > 0 && b.pivot.distance > 0;
    if (offset && !compatible_pivots(a, b)) return false;
    if (a.pos_ok && b.pos_ok && b.scale > 0.0f) {
        float d[3];
        for (int i = 0; i < 3; ++i) {
            d[i] = (b.pos[i] - a.pos[i]) + orbit * (b.fwd[i] - a.fwd[i]);
            if (offset)
                d[i] += b.pivot.side * (b.right[i] - a.right[i]) + b.pivot.up * (b.up[i] - a.up[i]);
        }
        const float limit = std::max(50.0f * b.scale, 0.25f * orbit);
        if (dot3(d, d) > limit * limit) return false;
    }
    return true;
}

Pose lerp_pose(const Pose& a, const Pose& b, float t, float orbit) {
    if (!a.ok || !b.ok || a.ngx != b.ngx || a.axis != b.axis || a.up_side != b.up_side) return b;
    if (dot3(a.fwd, b.fwd) < cut_cosine(a, b)) return b;  // a cut: not interpolated
    const auto unit = [](float v[3]) {
        const float n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (n > 1e-6f)
            for (int i = 0; i < 3; ++i) v[i] /= n;
    };
    Pose r = b;
    const bool offset = orbit > 0 && compatible_pivots(a, b);
    if (offset) {
        r.pivot.side = a.pivot.side + (b.pivot.side - a.pivot.side) * t;
        r.pivot.up = a.pivot.up + (b.pivot.up - a.pivot.up) * t;
        r.pivot.distance = a.pivot.distance + (b.pivot.distance - a.pivot.distance) * t;
    } else r.pivot = {};
    for (int i = 0; i < 3; ++i) {
        r.fwd[i] = a.fwd[i] + (b.fwd[i] - a.fwd[i]) * t;
        r.right[i] = a.right[i] + (b.right[i] - a.right[i]) * t;
        r.up[i] = a.up[i] + (b.up[i] - a.up[i]) * t;
    }
    unit(r.fwd);
    const float along = r.right[0] * r.fwd[0] + r.right[1] * r.fwd[1] + r.right[2] * r.fwd[2];
    for (int i = 0; i < 3; ++i) r.right[i] -= r.fwd[i] * along;
    unit(r.right);
    if (offset) {
        const float f = dot3(r.up, r.fwd), h = dot3(r.up, r.right);
        for (int i = 0; i < 3; ++i) r.up[i] -= f * r.fwd[i] + h * r.right[i];
        unit(r.up);
    }
    r.pitch = a.pitch + (b.pitch - a.pitch) * t;
    r.pos_ok = a.pos_ok && b.pos_ok;
    if (r.pos_ok)
        for (int i = 0; i < 3; ++i) {
            const auto arm = [i](const Pose& pose) {
                return pose.fwd[i] * pose.pivot.distance + pose.right[i] * pose.pivot.side + pose.up[i] * pose.pivot.up;
            };
            const float curve = offset ? (1 - t) * arm(a) + t * arm(b) - arm(r)
                : orbit * (a.fwd[i] + (b.fwd[i] - a.fwd[i]) * t - r.fwd[i]);
            r.pos[i] = a.pos[i] + ((b.pos[i] - a.pos[i]) * t + curve);
        }
    r.t = a.t + int64_t(double(b.t - a.t) * double(t));
    r.x = a.x + std::llround(double(b.x - a.x) * double(t));
    r.y = a.y + std::llround(double(b.y - a.y) * double(t));
    return r;
}

void turn_between(const Pose& from, const Pose& to, float& yaw, float& pitch) {
    Sample s{};
    std::memcpy(s.fwd, to.fwd, sizeof(s.fwd));
    s.pitch = to.pitch;
    const auto r = relative(from, s, from.pivot.distance > 0 ? from.screen_sign : right_sign(from), false, 0);
    yaw = r.yaw;
    pitch = r.pitch;
}

bool motion_at(int64_t qpc, const Pose& base, bool continue_turn, Motion& out, MotionOptions options) {
    out = Motion{};
    if (!base.ok) return false;
    const bool in_game = options.in_game;
    float orbit = options.orbit;
    const int64_t earliest = options.before_picture ? base.t - qpc_freq() / 10 : base.t;
    if (base.ngx && (qpc < earliest || qpc - base.t > qpc_freq() / 10)) return false;
    Sample s[kFrames];
    int n = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (const FrameCam& f : g_frames) {
            if (!f.valid || !f.orientation_ok || !f.input_qpc || f.ngx != base.ngx || f.up_axis != base.axis) continue;
            Sample& e = s[n++];
            e.t = f.input_qpc;
            e.x = f.input_x;
            e.y = f.input_y;
            e.present = f.present;
            e.has_index = f.has_index;
            e.index = f.index;
            std::memcpy(e.fwd, f.fwd, sizeof(e.fwd));
            std::memcpy(e.right, f.right, sizeof(e.right));
            std::memcpy(e.up, f.up, sizeof(e.up));
            e.pitch = f.pitch;
            e.pos_ok = f.position_ok;
            std::memcpy(e.pos, f.pos, sizeof(e.pos));
        }
    }
    if (!n) return false;
    std::sort(s, s + n, [](const Sample& a, const Sample& b) { return a.t < b.t; });
    // The picture's camera time: on the regular line of its shot for a continuous target.
    int64_t bt = base.t;
    if (options.before_picture && base.ngx) regular_times(s, n, base, bt);
    // Do not overshoot the upcoming picture while its capture is still queued.
    if (base.ngx && (in_game || options.smooth_picture)) {
        for (int i = 0; i < n; ++i)
            if (s[i].t > bt) {
                qpc = std::min(qpc, s[i].t);
                break;
            }
    }
    // The game's "right" vector should point right; the mouse measurement tells if it does not.
    const float flip = base.pivot.distance > 0 ? base.screen_sign : right_sign(base);
    // Movement needs the size of the game's units (a step or a cut?): its near plane.
    const bool moves = base.pos_ok && base.scale > 0.0f;
    if (options.fit_local && moves && n >= 2) {
        // Fit before interpolation: interpolating the eye on a chord makes the
        // subject slide. Never borrow a pair that doesn't include the picture.
        int i = 1;
        while (i + 1 < n && s[i].t <= bt) ++i;
        const Sample& a = s[i - 1];
        const Sample& b = s[i];
        if (a.pos_ok && b.pos_ok && (a.t == bt || b.t == bt) &&
            (!base.ngx || b.present == a.present + base.present_step) &&
            b.t > a.t && b.t - a.t <= qpc_freq() / 10) {
            double df[3], n2 = 0;
            for (int j = 0; j < 3; ++j) {
                df[j] = double(b.fwd[j]) - a.fwd[j];
                n2 += df[j] * df[j];
            }
            float radius;
            if (n2 >= 0.000025 && n2 < 0.16 && fit_pivot(a.pos, b.pos, df, n2, radius) && radius < 1000 * base.scale)
                orbit = out.local_orbit = radius;
        }
    }
    const float jump = std::max(50.0f * base.scale, base.ngx ? 0.25f * orbit : 0.0f);
    Rel r[kFrames];
    for (int i = 0; i < n; ++i) r[i] = relative(base, s[i], flip, moves, orbit);
    const auto within_gap = [&](int i) {
        const bool adjacent = options.grouped && !base.ngx && base.has_index && s[i].has_index &&
                              s[i - 1].has_index && s[i].index == s[i - 1].index + 1;
        return s[i].t - s[i - 1].t <= sample_gap_limit(adjacent);
    };
    const auto cut = [&](int i) {
        if (base.ngx && s[i].present != s[i - 1].present + base.present_step) return true;
        const Rel& a = r[i - 1];
        const Rel& b = r[i];
        const float turn = std::max(std::fabs(b.yaw - a.yaw), std::fabs(b.pitch - a.pitch));
        if (turn > kCut && (base.ngx || turn > asked_turn(s[i].x - s[i - 1].x, s[i].y - s[i - 1].y))) return true;
        if (!moves) return false;
        const float dx = b.move[0] - a.move[0], dy = b.move[1] - a.move[1], dz = b.move[2] - a.move[2];
        if (dx * dx + dy * dy + dz * dz <= jump * jump) return false;
        if (!options.depth_pivot || !s[i].pos_ok || !s[i - 1].pos_ok) return true;
        // An inferred orbit alone is not evidence of a cut. Check the actual eye step as well.
        float raw2 = 0;
        for (int j = 0; j < 3; ++j) {
            const float delta = s[i].pos[j] - s[i - 1].pos[j];
            raw2 += delta * delta;
        }
        return raw2 > jump * jump;
    };
    const auto set = [&](const Rel& v) {
        out.yaw = v.yaw;
        out.pitch = v.pitch;
        std::memcpy(out.move, v.move, sizeof(out.move));
    };
    // Before a direct frame's camera (MotionOptions::before_picture): back towards the previous
    // camera, only within the same shot and never past it. Without one, the frame's own camera.
    if (base.ngx && qpc < bt) {
        int i = 0;
        while (i < n && s[i].t < bt) ++i;
        const bool back = i > 0 && i < n && s[i].t == bt && bt - s[i - 1].t <= qpc_freq() / 10 && !cut(i);
        qpc = back ? std::max(qpc, s[i - 1].t) : bt;
    }
    // The pivot's motion is independent of angular velocity. A UE4 camera can
    // cover a full running stride between frames without rotating at all.
    const bool travel = options.smooth_travel && options.smooth_picture && !in_game && base.ngx && moves && orbit > 0;
    int b = 0;
    while (b < n && s[b].t <= qpc) ++b;
    if (in_game || base.ngx) {
        // Even a later camera received while a list is queued must belong to this shot.
        if ((qpc < bt && !(base.ngx && options.before_picture)) || qpc - bt > qpc_freq() / 4 || s[0].t > bt) return false;
        const int64_t through = std::max(qpc, options.check_through);
        for (int i = 1; i < n && s[i - 1].t < through; ++i) {
            if (s[i].t <= bt) continue;
            if (!within_gap(i) || cut(i)) return false;
        }
    }
    // An exact endpoint can land in either branch below. Accept only the
    // adjacent pair with valid positions, in the same shot as the picture.
    if (travel && qpc > bt) {
        const int next = b && s[b - 1].t == qpc ? b - 1 : b;
        if (next > 0 && next < n && s[next - 1].t == bt && s[next - 1].pos_ok && s[next].pos_ok)
            out.travel_phase = float(qpc - bt) / float(s[next].t - bt);
    } else if (travel && qpc < bt && b > 0 && b < n && s[b].t == bt && s[b - 1].pos_ok && s[b].pos_ok) {
        out.travel_phase = float(bt - qpc) / float(bt - s[b - 1].t);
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
        const bool discontinuous = cut(b);
        if (s[b - 1].t <= bt && s[b].t > bt) out.phase = float(qpc - bt) / float(s[b].t - bt);
        else if (qpc < bt && s[b].t == bt) out.phase = float(bt - qpc) / float(bt - s[b - 1].t);
        out.sampled = qpc == s[b - 1].t || (!discontinuous && within_gap(b));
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
    if (n >= 2 && !cut(n - 1)) {
        const Rel& prev = r[n - 2];
        const int64_t span = s[n - 1].t - s[n - 2].t;
        const int64_t freq = qpc_freq();
        int64_t budget = base.ngx ? freq * 16 / 1000 : freq / 20;
        if (base.ngx && !in_game && continue_turn && s[n - 1].t == bt && span > 0 && span <= freq / 10) {
            // At low frame rates 16 ms leaves most of a held pan motionless.
            // Continue only a consistent angular velocity, never across a cut.
            if (n >= 3 && !cut(n - 2)) {
                const int64_t dt = s[n - 2].t - s[n - 3].t;
                if (dt > 0 && dt <= freq / 10) {
                    const float k = float(span) / float(dt);
                    const float ax = (prev.yaw - r[n - 3].yaw) * k, ay = (prev.pitch - r[n - 3].pitch) * k;
                    const float bx = last.yaw - prev.yaw, by = last.pitch - prev.pitch;
                    const float error = (ax - bx) * (ax - bx) + (ay - by) * (ay - by);
                    if (error < 0.25f * (bx * bx + by * by)) {
                        budget = freq * 42 / 1000;
                        out.steady = true;
                    }
                    if (travel && s[n - 3].pos_ok && s[n - 2].pos_ok && s[n - 1].pos_ok) {
                        float change2 = 0, distance2 = 0;
                        for (int j = 0; j < 3; ++j) {
                            const float before = (prev.move[j] - r[n - 3].move[j]) * k;
                            const float now = last.move[j] - prev.move[j];
                            change2 += (before - now) * (before - now);
                            distance2 += now * now;
                        }
                        if (change2 < 0.25f * distance2)
                            out.travel_phase = float(std::min({qpc - bt, span, freq * 42 / 1000})) / float(span);
                    }
                }
            }
        }
        const int64_t ahead = std::min({qpc - s[n - 1].t, span, budget});
        if (s[n - 1].t == bt && span > 0) out.phase = float(ahead) / float(span);
        if (span > 0 && ahead > 0 && (!(in_game || base.ngx) || within_gap(n - 1))) {
            const float k = float(double(ahead) / double(span));
            // Raw mouse continuation adds its own orbit. Extrapolating the preceding turn's eye
            // movement as well would apply that orbit twice, even after a stop or reversal.
            if (continue_turn || !base.ngx) {
                // An established orbit is added by the caller. A steady turn alone
                // is no evidence that the subject will also keep translating.
                const float move_k = out.travel_phase > 0 ? out.travel_phase :
                    base.ngx && orbit > 0 ? float(std::min(ahead, freq * 16 / 1000)) / float(span) : k;
                for (int i = 0; i < 3; ++i) out.move[i] += (last.move[i] - prev.move[i]) * move_k;
            }
            if (continue_turn) {
                out.predicted_yaw = (last.yaw - prev.yaw) * k;
                out.predicted_pitch = (last.pitch - prev.pitch) * k;
                out.yaw += out.predicted_yaw;
                out.pitch += out.predicted_pitch;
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

void clear_mouse_history() {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    g_mouse_next = g_mouse_n = 0;
}

void record_mouse(int64_t qpc, int64_t x, int64_t y, int64_t lx, int64_t ly) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    MouseSample s{qpc, x, y};
    if (g_mouse_n) {
        s = g_mouse[(g_mouse_next + kMouse - 1) % kMouse];
        if (qpc <= s.qpc) return;
        s.qpc = qpc;
        s.advance(x, y);
    }
    s.lx = lx;
    s.ly = ly;
    g_mouse[g_mouse_next] = s;
    g_mouse_next = (g_mouse_next + 1) % kMouse;
    g_mouse_n = std::min(g_mouse_n + 1, kMouse);
}

static bool mouse_at_locked(int64_t qpc, MouseSample& out, bool* sampled = nullptr, bool interpolate = true) {
    if (sampled) *sampled = false;
    if (!g_mouse_n) return false;
    const int oldest = (g_mouse_next + kMouse - g_mouse_n) % kMouse;
    const MouseSample& last = g_mouse[(g_mouse_next + kMouse - 1) % kMouse];
    const MouseSample& first = g_mouse[oldest];
    if (sampled) *sampled = qpc >= first.qpc && qpc <= last.qpc;
    if (qpc >= last.qpc) {
        out = last;
        return true;
    }
    if (qpc < first.qpc) {
        out = first;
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
    out = a;
    if (!interpolate || qpc == a.qpc) return true;
    const MouseSample& b = g_mouse[(oldest + hi) % kMouse];
    const double t = b.qpc > a.qpc ? double(qpc - a.qpc) / double(b.qpc - a.qpc) : 0.0;
    out.qpc = qpc;
    out.advance(a.x + std::llround((double(b.x) - double(a.x)) * t),
                a.y + std::llround((double(b.y) - double(a.y)) * t));
    return true;
}

// Lead changes in steps at game reads. Keep the previous sample's offset
// while interpolating physical motion. Targets and travel stay physical.
bool game_mouse_at(int64_t qpc, int64_t& x, int64_t& y) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    MouseSample s;
    if (!mouse_at_locked(qpc, s)) return false;
    x = s.x + s.lx;
    y = s.y + s.ly;
    return true;
}

bool mouse_at(int64_t qpc, int64_t& x, int64_t& y, bool* sampled) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    MouseSample s;
    const bool ok = mouse_at_locked(qpc, s, sampled);
    if (g_mouse_n) {
        x = s.x;
        y = s.y;
    }
    return ok;
}

bool mouse_window(int64_t start, int64_t end, bool live, int64_t& x, int64_t& y, MouseTravel& travel) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    travel = {};
    MouseSample a, b;
    // The live counts already describe the endpoint. Don't interpolate
    // towards a newer report that arrived while acquiring the history lock.
    if (!mouse_at_locked(end, b, nullptr, !live)) return live;
    if (live) b.advance(x, y);
    else {
        x = b.x;
        y = b.y;
    }
    // With incomplete history the caller can still bound the net turn.
    if (start < end && start <= b.qpc && mouse_at_locked(start, a)) {
        travel.has_start = true;
        travel.x = b.travel.x - a.travel.x;
        travel.y = b.travel.y - a.travel.y;
    }
    return true;
}

bool mouse_range(int64_t start, int64_t end, int64_t& low, int64_t& high, int64_t& x) {
    std::lock_guard<std::mutex> lock(g_mouse_mutex);
    MouseSample a, b;
    if (start >= end || !mouse_at_locked(start, a) || !mouse_at_locked(end, b)) return false;
    x = b.x;
    low = std::min(a.x, b.x);
    high = std::max(a.x, b.x);
    for (int i = 1; i <= g_mouse_n; ++i) {
        const MouseSample& s = g_mouse[(g_mouse_next + kMouse - i) % kMouse];
        if (s.qpc <= start) break;
        if (s.qpc >= end) continue;
        low = std::min(low, s.x);
        high = std::max(high, s.x);
    }
    return true;
}

}  // namespace r2w::camera
