#pragma once
// The add-on's side of the mouse helper (see input_shared.h).
#include "common.h"
#include "input_shared.h"

namespace r2w {

class InputClient {
public:
    // Creates the shared block and starts reflex2warp_input.exe from the add-on's folder.
    bool start();
    void stop();
    // The helper's heartbeat moved within the last second.
    bool alive();
    // Running sums of raw mouse counts (right/down positive).
    void read(int64_t& x, int64_t& y) const {
        if (!shared_) { x = y = 0; return; }
        x = shared_->acc_x;
        y = shared_->acc_y;
    }
    int64_t events() const { return shared_ ? shared_->events : 0; }
    int64_t last_event_qpc() const { return shared_ ? shared_->last_qpc : 0; }
    const char* status() const { return status_; }

private:
    HANDLE mapping_ = nullptr;
    InputShared* shared_ = nullptr;
    HANDLE process_ = nullptr;
    int64_t last_beat_ = -1, last_beat_qpc_ = 0;
    const char* status_ = "not started";
};

extern InputClient g_input;

}  // namespace r2w
