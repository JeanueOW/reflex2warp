#pragma once

#include <cmath>
#include <cstdint>

namespace r2w::camera::input {

struct Step {
    int64_t qpc = 0;
    double dx = 0.0, dy = 0.0;    // raw counts, right and down
    double yaw = 0.0, pitch = 0.0; // camera degrees, right and up
    double degrees = 0.0;
};

// Some games turn the camera only part of the way to the counts they read and leave a share of the rest for the next
// frame (Atomic Heart: 0.26). Such a picture has not reached its counts yet. During a steady turn it is a constant
// step behind, but every change of Draw Ahead's lead came out as a jerk. One axis of the camera.
struct Easing {
    double share = 0;   // of what is left to turn, still left after a frame (0: the camera turns the whole way)
    double behind = 0;  // counts the camera has read but not turned by yet
    double lead = 0;    // Draw Ahead's part of the counts it did turn by

    // A frame that read `moved` more counts and turned the camera by `turn`. `next`: it follows the last one directly.
    void observe(double moved, double drawn_ahead, double turn, bool next) {
        if (next && linked && turn != 0) learn(moved, turn);
        before = turn;
        linked = next;
        behind = share * (behind + moved);
        lead = drawn_ahead + share * (lead - drawn_ahead);
    }

    // Another shot, or a gap in the frames. What the game does with the mouse stays known.
    void restart() {
        behind = lead = before = 0;
        linked = false;
    }

private:
    double before = 0;  // the turn of the last frame
    bool linked = false;
    // Decaying sums for the fit turn = a * moved + share * before.
    double mm = 0, mb = 0, bb = 0, mt = 0, bt = 0, tt = 0;
    int turns = 0;

    void learn(double moved, double turn) {
        constexpr double keep = 0.99;
        mm = keep * mm + moved * moved;
        mb = keep * mb + moved * before;
        bb = keep * bb + before * before;
        mt = keep * mt + moved * turn;
        bt = keep * bt + before * turn;
        tt = keep * tt + turn * turn;
        if (++turns < 60 || !(mm > 0)) return;
        // During a perfectly steady turn both explanations are the same.
        const double det = mm * bb - mb * mb;
        const double whole = tt - mt * mt / mm;  // what counts alone leave unexplained of the turns, squared
        if (!(det > 1e-4 * mm * bb)) return;
        const double a = (mt * bb - bt * mb) / det, s = (bt * mm - mt * mb) / det;
        const double eased = tt - a * mt - s * bt;
        if (s > 0.05 && s < 0.45 && eased < 0.01 * tt && eased < 0.25 * whole) {
            share = s;
            return;
        }
        // Back to the whole way only if that explains the turns clearly better. A menu, a script or a gamepad fits
        // neither, and an even turn fits both: no reason to change.
        const double rest = mt - share * mb, now = tt - 2 * share * bt + share * share * bb - rest * rest / mm;
        if (whole < 0.01 * tt && whole < 0.25 * now) share = 0;
    }
};

// How far down and up the game lets the player look, in degrees. There it throws away the counts that go further, so
// Draw Ahead must not lead past that angle: the view would bounce off it as the lead comes back.
struct LookLimit {
    static constexpr double open = 90;
    double low = -open, high = open;

    // One frame: the turn its new counts ask for and the turn it made, in degrees to the right and up. `angle`: where
    // it looks now. A camera that came here with the mouse and stays, under a steady push and while it still follows
    // sideways, has reached its limit. In a menu or a scene it follows neither way.
    void observe(double ask_x, double turn_x, double ask_y, double turn_y, double angle) {
        if (angle < low - 0.05) low = -open;
        if (angle > high + 0.05) high = open;
        if (std::fabs(ask_x) >= 0.1) {
            if (turn_x / ask_x > 0.5) ++follows;
            else came = still = follows = 0;
        }
        if (std::fabs(ask_y) < 0.1) return;
        const int side = ask_y > 0 ? 1 : -1;
        const double share = turn_y / ask_y;
        if (share > 0.5) came = side;
        else if (side != came) came = 0;
        if (std::fabs(share) > 0.02 || !came) still = follows = 0;
        else if (++still >= 3 && follows >= 2) (side > 0 ? high : low) = angle;
    }

private:
    int came = 0, still = 0, follows = 0;
};

inline bool stick_active(int lx, int ly, int rx, int ry) {
    return std::abs(lx) > 7849 || std::abs(ly) > 7849 || std::abs(rx) > 8689 || std::abs(ry) > 8689;
}

// A vertical limit, recoil or auto-centring can affect one axis while the other
// still tracks perfectly. Test the two axes separately at the same candidate lag.
struct AxisFit {
    double dot = 0, mouse2 = 0, camera2 = 0;
    double mouse_sum = 0, camera_sum = 0;
    int agree = 0, count = 0;

    void add(double mouse, double camera) {
        dot += mouse * camera;
        mouse2 += mouse * mouse;
        camera2 += camera * camera;
        mouse_sum += mouse;
        camera_sum += camera;
        ++count;
        if (mouse * camera > 0.00001) ++agree;
    }

    double score(bool direct, bool tracking) const {
        if (dot <= 0 || !agree || mouse2 < 0.000025 || camera2 < 0.000025) return 0;
        // A short flick may have only a single non-zero sample. Require a
        // particularly close match for those. Direct cameras have no input marker.
        if (direct && (agree < 3 || mouse2 <= 0.04 || camera2 <= 0.04)) return 0;
        const double threshold = agree < 3 || camera2 < 0.0025 ? 0.90 : 0.65;
        // A fresh installation may be far from the game's sensitivity. Let
        // several tightly correlated samples bootstrap automatic calibration.
        const bool strong = agree >= 5 && dot * dot >= 0.95 * mouse2 * camera2;
        const double limit = direct ? 25.0 : strong ? 1024.0 : 64.0;
        if (camera2 * limit <= mouse2 || camera2 >= limit * mouse2 || dot * dot < threshold * mouse2 * camera2) return 0;
        // A script can pan at constant speed as the mouse accelerates and
        // slows down. Don't restart for that coincidence. A camera that was
        // already following can hit its speed limit without losing the turn.
        if (!direct && !tracking && count >= 5 && camera_sum * camera_sum > 0.999 * count * camera2 &&
            mouse_sum * mouse_sum < 0.999 * count * mouse2 && dot * dot < 0.999 * mouse2 * camera2) return 0;
        return dot * dot / (mouse2 * camera2);
    }
};

struct Match {
    double score = 0, counts = 0;
    int lag = -1;  // half frames
    void consider(double fit, double input, int offset, int previous) {
        // Keep the previous offset when several delays explain the turn
        // almost equally well. A steady pan does not disambiguate them.
        const auto ranked = [previous](double s, int i) { return s > 0 && i == previous ? s + 0.015 : s; };
        if (ranked(fit, offset) <= ranked(score, lag)) return;
        score = fit;
        counts = input;
        lag = offset;
    }
};

struct Response {
    Match x, y;
    bool follows() const { return x.score > 0 || y.score > 0; }
};

// Compare steps, including those on both sides of reversals. A left-right
// sweep can have zero net displacement even when the camera follows exactly.
template <int N>
Response match_sweep(const Step (&steps)[N], int next, int64_t now, int64_t frequency, double yaw, double pitch,
                     bool direct, bool tracking = false, int lag_x = -1, int lag_y = -1) {
    Response best;
    // Four frames are only 17 ms at 240 Hz. Allow the same response time at high
    // rates as at low ones. Direct DLSS keeps its existing four-frame bound.
    const int64_t max_delay = direct ? frequency * 14 / 100 : frequency / 10;
    for (int half_frames = 0; half_frames <= 2 * (N - 1) && (!direct || half_frames <= 8); ++half_frames) {
        const int lag = half_frames / 2, blend = half_frames % 2;
        const auto& oldest = steps[(next + N - 1 - lag - blend) % N];
        if (!oldest.qpc || now - oldest.qpc > max_delay) break;
        AxisFit horizontal, vertical;
        for (int i = 0; i + lag + blend < N; ++i) {
            const auto& c = steps[(next + N - 1 - i) % N];
            const auto& m = steps[(next + N - 1 - i - lag) % N];
            // Reports on opposite sides of a frame boundary may drive one camera step.
            const auto& prev = steps[(next + N - 1 - i - lag - blend) % N];
            if (!prev.qpc || prev.qpc > m.qpc || m.qpc > c.qpc || c.qpc > now || now - prev.qpc > frequency * 45 / 100) break;
            if (c.qpc - prev.qpc > max_delay) continue;
            horizontal.add(yaw * (m.dx + prev.dx) * 0.5, c.yaw);
            vertical.add(pitch * (m.dy + prev.dy) * 0.5, c.pitch);
        }
        const auto& newer = steps[(next + N - 1 - lag) % N];
        best.x.consider(horizontal.score(direct, tracking), (newer.dx + oldest.dx) * 0.5, half_frames, lag_x);
        best.y.consider(vertical.score(direct, tracking), (newer.dy + oldest.dy) * 0.5, half_frames, lag_y);
        if (direct && best.follows()) break;
        // A nearly exact fit on each moving axis leaves no useful work at
        // higher offsets. Always try the previous candidates before stopping.
        if (half_frames >= lag_x && half_frames >= lag_y && best.follows() &&
            (best.x.score >= 0.99999 || horizontal.mouse2 == 0 || horizontal.camera2 == 0) &&
            (best.y.score >= 0.99999 || vertical.mouse2 == 0 || vertical.camera2 == 0)) break;
    }
    return best;
}

template <int N>
bool follows_sweep(const Step (&steps)[N], int next, int64_t now, int64_t frequency, double yaw, double pitch) {
    return match_sweep(steps, next, now, frequency, yaw, pitch, false).follows();
}

// Classify camera response once per game camera, independently of how many
// interpolated pictures were presented between samples.
struct FollowState {
    static constexpr int capacity = 128;  // 450 ms even at 240 game frames/s
    Step steps[capacity] = {};
    int next = 0, value = -1;
    int64_t mismatch_since = 0;
    Response match;
    const char* reason = "waiting for input";

    int observe(Step step, int64_t frequency, double yaw, double pitch, bool direct, bool active, bool recent) {
        steps[next] = step;
        next = (next + 1) % capacity;
        const int64_t now = step.qpc;
        double travel = 0, settled = 0, degrees = 0, recent_degrees = 0;
        int intervals = 0;
        for (int k = 0; k < capacity; ++k) {
            const Step& s = steps[(next + capacity - 1 - k) % capacity];
            const int64_t age = now - s.qpc;
            if (!s.qpc || age < 0 || age > frequency * 450 / 1000) break;
            ++intervals;
            const double counts = std::fabs(s.dx) + std::fabs(s.dy);
            travel += counts;
            degrees += s.degrees;
            if (age <= frequency / 5) recent_degrees += s.degrees;
            if (age >= frequency * 80 / 1000) settled += counts;
        }

        // Use travel, not net displacement, to recognise an active mouse. A
        // reversal can return to the starting point with substantial input.
        match = travel >= 5 && degrees >= (direct ? 0.25 : 0.05)
                    ? match_sweep(steps, next, now, frequency, yaw, pitch, direct, value == 1, match.x.lag, match.y.lag)
                    : Response{};
        const bool controller = (active && (recent_degrees >= 0.5 || travel < 2)) ||
                                (recent && travel < 2 && (recent_degrees >= 0.5 || value <= 0));
        if (match.follows() || controller) {
            mismatch_since = 0;
            value = 1;
            reason = match.follows() ? "matched mouse turn" : "controller or movement input";
        } else {
            // Only negative evidence excludes the newest 80 ms of input. Wait
            // for persistent disagreement before hiding the presenter.
            const bool ignored = intervals >= 3 && settled >= 8;
            const bool scripted = travel < 2 && !recent && recent_degrees >= 0.5;
            if (!ignored && !scripted) mismatch_since = 0;
            else if (!mismatch_since) mismatch_since = now;
            else if (now - mismatch_since >= frequency * 150 / 1000) {
                value = 0;
                if (scripted) reason = "camera moving without input";
                else if (degrees < 0.25) reason = "camera still during mouse motion";
                else reason = "camera and mouse motion disagree";
            }
        }
        return value;
    }
};

}  // namespace r2w::camera::input
