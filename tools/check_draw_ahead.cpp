// Plays hand motions through Draw Ahead's prediction (src/draw_ahead.h) as the mouse reader does. A steady turn must
// keep most of its lead, and keep it steady. Before a stop or a turn the other way the lead must end where the hand does.
#include "../src/draw_ahead.h"
#include <cstdio>
#include <vector>

using namespace r2w;

constexpr int64_t kSecond = 10'000'000;
constexpr double kCounts = 9.0;     // per degree
constexpr double kHorizon = 0.042;  // Draw Ahead 0.70 at 60 ms from input to warp
constexpr double kUndo = 2.1;       // degrees the warp can take back with Frame Generation

struct Report { int64_t t, x, y; };

struct Result {
    double past = 0;  // the most degrees past everywhere the hand went, beyond what the warp takes back
    double kept = 0;  // the lead as a share of the hand's motion
    double shake = 0;  // how much the lead changes from one read to the next, mean degrees
};

// `rate` reports a second, of whole counts and only while the hand moves. `late` times a second the mouse thread wakes
// 4 ms late and stamps all the reports it finds at once. The game reads about every 9 ms.
template <class Path>
Result play(Path path, double from, double to, int rate, int late, double undo) {
    std::vector<Report> ring{{0, 0, 0}};
    std::vector<int64_t> waiting;
    ahead::Hand hand;
    Result result;
    double leads = 0, moved = 0, next_read = from, last = NAN;
    int changes = 0;
    int64_t sent = 0;
    for (int i = 1; i < int(to * rate); ++i) {
        const double t = double(i) / rate;
        const int64_t now = std::llround(t * kSecond), x = std::llround(path(t) * kCounts);
        if (x != sent) waiting.push_back(x);
        sent = x;
        if (late && std::fmod(t, 1.0 / late) < 0.004) continue;
        for (const int64_t report : waiting) {
            ring.push_back({now, report, 0});
            if (!hand.t || now - hand.t >= kSecond / 2000)
                ahead::observe(hand, [&](uint64_t k) { return ring[ring.size() - 1 - k]; }, ring.size() - 1, kSecond);
        }
        waiting.clear();
        if (t < next_read) continue;
        next_read = t + 0.009;
        const double since = double(now - hand.t) / kSecond, here = path(t);
        const double lead = ahead::rests(hand, since) ? 0 : ahead::lead(hand.x, since, kHorizon, undo * kCounts, 20 * kCounts) / kCounts;
        double low = here, high = here;
        for (double s = 0; s < 2 * kHorizon; s += 0.001) {
            low = std::min(low, path(t + s));
            high = std::max(high, path(t + s));
        }
        result.past = std::max({result.past, here + lead - high - undo, low - undo - here - lead});
        leads += std::fabs(lead);
        moved += std::fabs(path(t + kHorizon) - here);
        if (last == last) result.shake += std::fabs(lead - last), ++changes;
        last = lead;
    }
    result.kept = leads / moved;
    result.shake /= std::max(1, changes);
    return result;
}

// Strokes from side to side as smooth as a hand's, each `size` degrees in `time` seconds, with pauses of 0.1 s.
double strokes(double t, double size, double time) {
    const double phase = std::fmod(t, 2 * (time + 0.1));
    const bool back = phase >= time + 0.1;
    const double u = std::min(1.0, (back ? phase - time - 0.1 : phase) / time);
    const double s = u * u * u * (10 - 15 * u + 6 * u * u);
    return size * (back ? 1 - s : s);
}

int main() {
    bool failed = false;
    double most = 0, least = 1, shake = 0;
    for (int rate : {125, 500, 1000, 8000}) {
        for (int late : {0, 4}) {
            const auto require = [&](bool ok, const char* what, double value, const Result& r) {
                if (ok) return;
                failed = true;
                std::fprintf(stderr, "Draw Ahead test failed: %s %g at %d Hz, %d late wake-ups/s: %.2f deg past the hand, %.0f%% of the lead, changes by %.2f deg\n",
                             what, value, rate, late, r.past, r.kept * 100, r.shake);
            };
            for (double speed : {8.0, 60.0, 300.0}) {  // the stopping distance has no say here
                const auto r = play([=](double t) { return speed * t; }, 0.1, 2, rate, late, 20);
                require(r.kept > 0.8 && r.kept < 1.1 && (late || r.shake < 1), "steady turn, deg/s:", speed, r);
                least = std::min(least, r.kept);
                if (!late) shake = std::max(shake, r.shake);
            }
            // Four reports of a 125 Hz mouse already take longer than the usual fit.
            const double limit = rate < 500 ? 3.5 : late ? 2 : 1.2;
            for (double hz : {1.5, 2.5, 4.0}) {
                const auto r = play([=](double t) { return 75 / hz * std::sin(6.28318530718 * hz * t); }, 1, 4, rate, late, kUndo);
                require(r.past < limit, "swings a second:", hz, r);
                most = std::max(most, r.past);
            }
            for (double time : {0.15, 0.25}) {
                const auto r = play([=](double t) { return strokes(t, 40, time); }, 1, 4, rate, late, kUndo);
                require(r.past < limit, "strokes, seconds:", time, r);
                most = std::max(most, r.past);
            }
        }
    }
    if (failed) return 1;
    std::printf("Draw Ahead OK: at most %.2f deg past a hand that stops or turns round, at least %.0f%% of the lead in steady turns, changing by %.2f deg, 125-8000 Hz, late wake-ups\n",
                most, least * 100, shake);
    return 0;
}
