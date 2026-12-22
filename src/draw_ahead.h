#pragma once
// Draw Ahead's prediction: how far the hand will still go, from its latest mouse reports. No Windows or game types
// here: tools/check_draw_ahead.cpp plays hand motions through the same code.
//
// Frames on their way to the screen cannot be taken back when the hand stops or turns round. A lead longer than the
// hand's stopping distance carries them past that point, and the warp returns only a few degrees of it (about two
// with Frame Generation): the view overshoots and springs back. So the lead stays within the stopping distance.
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace r2w::ahead {

constexpr double kWindow = 0.012;    // seconds of reports in the fit: enough whole counts, yet braking shows soon
constexpr double kMemory = 1.2;      // seconds for the memory of hard braking to fade to 37%
constexpr double kSlowStop = 0.050;  // seconds to a stop, for a hand that has not braked harder lately
constexpr double kReaction = 0.005;  // seconds a steady hand still covers before it brakes that hard

// One axis at the newest fitted report, in counts and seconds.
struct Axis {
    double speed = 0, accel = 0;
    double brake = 0;  // the hardest change of speed lately
};

struct Hand {
    Axis x, y;
    double interval = 0;  // mean time between the fitted reports
    int64_t t = 0;        // the newest of them (0: none yet)
};

// Fits a parabola through the newest reports by least squares. at(i) is the report i places before the newest one:
// its time `t` and the running totals `x` and `y`. `count` of them exist.
template <class At>
void observe(Hand& hand, At at, uint64_t count, int64_t frequency) {
    if (!count) return;
    const auto newest = at(0);
    const double tick = 1.0 / double(frequency);
    const double keep = hand.t ? std::exp(-std::max(0.0, double(newest.t - hand.t) * tick) / kMemory) : 0.0;
    double s[5] = {1}, px[3] = {}, py[3] = {};
    double span = 0, dx = 0, dy = 0;
    int n = 1;
    for (uint64_t i = 1; i < count && i < 1024; ++i) {
        const auto r = at(i);
        const double back = double(newest.t - r.t) * tick;
        // A mouse thread that wakes late stamps all the reports it finds at once. Only the last one's time is right.
        if (back - span < 0.0003 && back >= span) continue;
        // At least four reports, for a mouse that sends one every 8 ms or a slow hand. Never across a pause.
        if (back < span || back - span > 0.025 || back > 0.040 || (back > kWindow && n >= 4)) break;
        span = back;
        dx = double(r.x - newest.x);
        dy = double(r.y - newest.y);
        double p = 1;
        for (int k = 0; k < 5; ++k, p *= -back / kWindow) {
            s[k] += p;
            if (k < 3) px[k] += p * dx, py[k] += p * dy;
        }
        ++n;
    }
    const double line = s[0] * s[2] - s[1] * s[1], cross = s[1] * s[2] - s[0] * s[3];
    const double c0 = s[2] * s[4] - s[3] * s[3], c1 = s[2] * s[3] - s[1] * s[4], c2 = s[1] * s[3] - s[2] * s[2];
    const double det = s[0] * c0 + s[1] * c1 + s[2] * c2;
    const bool curve = n >= 4 && span >= kWindow / 4 && det > 1e-9;
    // Rounding to whole counts (variance 1/12) bends the curve by itself. Without this a steady turn's lead trembles.
    const double noise = curve ? line / det / 12 : 0;
    const auto fit = [&](Axis& a, const double (&p)[3], double moved) {
        const double before = std::fabs(a.accel);
        a.brake *= keep;
        if (!curve) {  // just started: the mean speed, still too low
            a.speed = -moved / std::max(span, kWindow / 3);
            a.accel = 0;
            return;
        }
        double bend = (c2 * p[0] + cross * p[1] + line * p[2]) / det;
        bend *= bend * bend / (bend * bend + noise);
        a.speed = (s[0] * (p[1] - bend * s[3]) - s[1] * (p[0] - bend * s[2])) / line / kWindow;
        a.accel = 2 * bend / (kWindow * kWindow);
        // A hand can brake as hard as it speeds up. Two fits have to agree: one late report is not a hard stop.
        a.brake = std::max(a.brake, std::min(before, std::fabs(a.accel)));
    };
    fit(hand.x, px, dx);
    fit(hand.y, py, dy);
    hand.interval = n > 1 ? span / (n - 1) : 0;
    hand.t = newest.t;
}

// A moving hand sends reports steadily. Without one for this long it has stopped.
inline bool rests(const Hand& hand, double since) { return !hand.t || since > std::max(0.005, 2 * hand.interval); }

// How far one axis will go within `horizon` seconds, in counts. `since`: seconds since the fitted report. `undo`: what
// the warp can take back, `most`: the largest lead, both in counts.
inline double lead(const Axis& a, double since, double horizon, double undo, double most) {
    const double side = a.speed < 0 ? -1.0 : 1.0;
    const double slowing = std::max(0.0, -side * a.accel);
    const double v = std::fabs(a.speed) - slowing * since;
    if (!(v > 0 && horizon > 0)) return 0;
    // If the hand goes on as it does now. One that slows down comes to a stop here and never turns round: a hand that
    // only stops looks the same, and its view would swing back.
    const double t = slowing * horizon > v ? v / slowing : horizon;
    const double coast = (v - 0.5 * slowing * t) * t;
    // If it brakes from now on, as hard as it did lately.
    const double brake = std::max(a.brake, v / kSlowStop);
    const double stop = v * (0.5 * v / brake + kReaction * (1 - std::min(1.0, slowing / brake)));
    return side * std::min({coast, stop + undo, most});
}

}  // namespace r2w::ahead