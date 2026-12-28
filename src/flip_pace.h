#pragma once
// Frame Generation hands its pictures over evenly, but the GPU takes longer over some of them: a generated one has more
// to prepare, and the game's next frame is in the way. In Atomic Heart (45 fps made into 90) they reached the screen
// about 8 and 15 ms apart by turns, not 11.5. So each picture reads the mouse and goes to the screen a fixed time after
// its hand-over, one that nearly all of them can keep. No Windows or game types here: tools/check_frame_generation.cpp
// plays recorded timings through it.
#include <algorithm>
#include <cstdint>

namespace r2w::fg {

struct Pace {
    static constexpr int kKept = 64, kEnough = 32;
    int64_t read = 0, show = 0;  // ticks after the hand-over (0: as soon as the GPU can)

    // `ready`: from the hand-over until the GPU was free for the picture. `work`: from the mouse read until it was done.
    void add(int64_t ready, int64_t work) {
        waits[place] = ready;
        works[place] = work;
        place = (place + 1) % kKept;
        count = std::min(count + 1, kKept);
    }

    // Before each picture. `gap`: from one hand-over to the next (0: they do not come evenly).
    void step(int64_t gap, int64_t second) {
        int64_t to_read = 0, to_show = 0;
        // A queue that is still busy when a picture comes also does other work, perhaps the game's: never hold that up.
        if (gap > 0 && count >= kEnough && most(waits) <= gap * 2 / 5) {
            to_read = most(waits) + second / 10000;
            // On the screen before the next one is handed over, or each picture would wait for the last.
            to_show = std::min(to_read + most(works) + second / 5000, gap * 17 / 20);
        }
        // Slowly: a change shifts the pictures on the screen.
        const int64_t slow = std::max<int64_t>(second / 20000, 1);
        read += std::clamp(to_read - read, -slow, slow);
        show += std::clamp(to_show - show, -slow, slow);
    }

private:
    int64_t waits[kKept] = {}, works[kKept] = {};
    int place = 0, count = 0;

    // Nine in ten are no longer than this.
    int64_t most(const int64_t (&values)[kKept]) const {
        int64_t sorted[kKept];
        std::copy_n(values, count, sorted);
        const int at = count * 9 / 10;
        std::nth_element(sorted, sorted + at, sorted + count);
        return sorted[at];
    }
};

}  // namespace r2w::fg
