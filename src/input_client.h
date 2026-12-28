#pragma once
// In-process mouse input with a shared-memory fallback (see input_shared.h).
#include "common.h"
#include "input_shared.h"
#include <atomic>
#include <cmath>

namespace r2w {

// The file name of the module a function's first instructions jump into, following an inline hook through its
// relay ("allocated memory" when it ends outside any module). Empty when the function does not start with a jump
// or the jump stays within its own module.
std::string hook_owner(const void* function);

// Starts exe with the given command line and folder, past hooks on kernel32's CreateProcessW (see
// input_client.cpp). The new process's DLL search prefers System32. Returns ERROR_SUCCESS or the Windows error.
DWORD launch_process(const std::wstring& exe, std::wstring cmdline, const std::wstring& folder, PROCESS_INFORMATION& pi);

struct DrawAhead {
    std::atomic<float> share{0}, yaw{0}, pitch{0};
    std::atomic<float> undo_yaw{0}, undo_pitch{0};  // radians the warp can take back of a lead that was too long
    std::atomic<bool> vertical{false}, follows{false}, calibrating{false}, trust_x{false}, trust_y{false};
    std::atomic<int64_t> reach{0}, lag{0}, able{0}, x{0}, y{0}, settles{0};
    // The newest shown camera's angle above the horizon (low half, in billionths of a radian) and the lowest 32 bits of
    // the counts it was drawn with, in one value so that they always belong together.
    static constexpr int32_t kUnseen = INT32_MIN;
    std::atomic<uint64_t> look{uint32_t(kUnseen)};
    void looks(float angle, int64_t counts) {
        const int32_t up = std::fabs(angle) < 2 ? int32_t(double(angle) * 1e9) : kUnseen;  // (also when it is NaN)
        look = uint64_t(uint32_t(counts)) << 32 | uint32_t(up);
    }
    // Where the game looks once it has turned by all counts up to `counts` (NaN: not known).
    double looks_at(int64_t counts) const {
        const uint64_t v = look;
        const int32_t up = int32_t(uint32_t(v));
        return up == kUnseen ? NAN : up * 1e-9 + double(int32_t(uint32_t(counts) - uint32_t(v >> 32))) * pitch.load();
    }
    double ahead() const { return double(share.load()) * reach.load() - lag.load(); }
    int pause(int64_t now) const;
    static const char* reason(int i);
};
extern DrawAhead g_ahead;

class InputClient {
public:
    // Called after hooks::init, outside the loader lock.
    bool start();
    void suspend();  // release the window and restore registration before device teardown
    void stop();
    // Only the present thread checks the process. The overlay reads the published result.
    void poll();
    bool in_process_active() const;
    bool alive() const { return in_process_active() || status_.load() == kRunning; }
    // Latest arrival for Latewarp, last successful RID_INPUT reads for the rendered camera.
    void read(int64_t& x, int64_t& y) const;
    void read_consumed(int64_t& x, int64_t& y, int64_t* lx = nullptr, int64_t* ly = nullptr) const;
    void lead(int64_t& x, int64_t& y) const { x = g_ahead.x; y = g_ahead.y; }
    int64_t events() const;
    int64_t last_event_qpc() const;
    const char* status() const { return in_process_active() ? "running (in-process Raw Input)" : status_.load(); }

private:
    bool start_helper();
    HANDLE mapping_ = nullptr;
    InputShared* shared_ = nullptr;
    HANDLE process_ = nullptr;
    int64_t last_beat_ = -1, last_beat_qpc_ = 0;
    static constexpr char kRunning[] = "running (Raw Input)";
    char exit_status_[48]{};
    std::atomic<const char*> status_{"not started"};
};

extern InputClient g_input;

}  // namespace r2w
