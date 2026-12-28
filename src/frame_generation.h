#pragma once

#include <cstdint>

namespace r2w::fg {

// Count complete groups of presents between successive Reflex markers. The first
// group can be partial. One short group should not change the next frame's timing.
struct Cadence {
    uint32_t index = 0, place = 0, size = 0;
    uint32_t candidate = 0, repeats = 0, estimate = 0;
    bool have_index = false, complete = false, reported = false;

    uint32_t next(uint32_t frame, uint32_t batch_size = 0) {
        if (have_index && frame == index) {
            ++place;
            return 0;
        }
        const bool adjacent = have_index && frame == index + 1;
        const uint32_t count = adjacent && complete ? place + 1 : 0;
        if (count && count <= 8) {
            repeats = count == candidate ? repeats + 1 : 1;
            candidate = count;
            if (repeats >= 2) estimate = count;
        } else {
            repeats = 0;
            if (!adjacent) estimate = 0;
        }
        // Dynamic MFG can change the multiplier every game frame. A verified
        // count belongs only to this token. Never retime a group partway through
        // or let a single report change the independent marker-based estimate.
        reported = batch_size >= 2 && batch_size <= 8;
        size = reported ? batch_size : estimate;
        complete = adjacent;
        have_index = true;
        index = frame;
        place = 0;
        return count;
    }

    bool generated() const { return place + 1 < size; }
    bool original() const { return size && place + 1 == size; }
    float fraction() const { return generated() ? float(place + 1) / float(size) : 1.0f; }
};

// Which game frame a presented picture belongs to. DLSS-G presents on its own thread: the game's newest
// PRESENT_START can already be the next frame's while the last picture of this one is still to come. Its own
// marker for the present (Streamline's asynchronous PRESENT_START) names the frame. Without it, a picture that is
// still missing from the current group stays in it, unless that happens to group after group: then the count is off.
//
// Streamline 2.4's sl.dlss_g gives the generated pictures and the rendered one the same frame, that of the game's
// PRESENT_START, on the presenting thread right before Present. The name is used once the pictures bear it out:
// in order, close behind the game and never ahead of the interpolation that makes them ("evaluated"). With the GPU
// a frame behind, most pictures belong to the frame before the game's newest marker (Atomic Heart: 9 in 10).
struct PresentOrder {
    static constexpr int kTrusted = 16, kMostTrust = 48;
    static constexpr unsigned kMaxLate = 3, kMostBehind = 3;
    uint32_t index = 0, last_own = 0;
    unsigned shown = 0, late = 0;
    int trust = 0;
    bool have = false, have_own = false, held = false, group_held = false, exact = false, free_run = false;

    uint32_t next(uint32_t newest, bool has_own, uint32_t own, uint32_t size, const uint32_t* evaluated = nullptr) {
        held = exact = false;
        if (has_own) {
            const uint32_t behind = newest - own;
            const bool fits = behind <= kMostBehind && have_own && own - last_own <= 1 &&
                              !(evaluated && int32_t(*evaluated - own) < 0);
            trust = fits ? (trust < kMostTrust ? trust + 1 : trust) : (trust > 8 ? trust - 8 : 0);
            last_own = own;
            have_own = true;
            exact = trust >= kTrusted && behind <= kMostBehind;
        }
        uint32_t frame = exact ? own : newest;
        if (!exact && have && frame != index) {
            const uint32_t ahead = frame - index;
            const bool missing = size >= 2 && shown < size;
            if (ahead > 2) {
                late = 0;
            } else if (!missing) {
                if (ahead == 2) frame = index + 1;  // both of its markers came before its first picture
                if (!group_held) {
                    late = 0;
                    free_run = false;
                }
            } else if (!free_run) {
                if (!group_held) ++late;
                if (late <= kMaxLate) {
                    held = group_held = true;
                    ++shown;
                    return index;
                }
                free_run = true;
                late = 0;
            }
        }
        if (have && frame == index) {
            ++shown;
        } else {
            shown = 1;
            group_held = false;
        }
        index = frame;
        have = true;
        return index;
    }
};

// The presenter's next picture among the sets the GPU has finished (`seq`: their publication numbers, 0 for none),
// newer than the one on screen (`shown`): the newest; with frame generation (`in_order`) the oldest not shown yet,
// so that two pictures finished within one refresh are both shown (the newest alone would leave one out and show
// the next one twice), but at most `behind` pictures behind the newest: the older ones are then left out.
// -1: nothing newer.
inline int next_picture(const uint64_t* seq, const bool* finished, int n, uint64_t shown, bool in_order, int behind = 1) {
    int order[16];
    int count = 0;
    for (int i = 0; i < n && count < 16; ++i) {
        if (!finished[i] || seq[i] <= shown) continue;
        int k = count++;
        for (; k > 0 && seq[order[k - 1]] > seq[i]; --k) order[k] = order[k - 1];
        order[k] = i;
    }
    if (!count) return -1;
    if (!in_order) return order[count - 1];
    const int k = count - 1 - behind;
    return order[k > 0 ? k : 0];
}

// Only the game's alpha mask can confirm a menu under FG. A difference
// between interpolated and rendered colour can cover the entire scene.
struct Menu {
    uint32_t index = 0;
    unsigned high = 0, low = 0;
    bool paused = false;

    void observe(uint32_t frame, bool large) {
        if ((high || low) && frame == index) return;
        if (frame != index + 1) *this = {};
        index = frame;
        if (large) {
            low = 0;
            if (++high >= 3) paused = true;
        } else {
            high = 0;
            if (++low >= 2) paused = false;
        }
    }
};

}  // namespace r2w::fg
