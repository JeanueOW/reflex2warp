#pragma once
// In-process mouse input with a shared-memory fallback (see input_shared.h).
#include "common.h"
#include "input_shared.h"
#include <atomic>

namespace r2w {

// The file name of the module a function's first instructions jump into, following an inline hook through its
// relay ("allocated memory" when it ends outside any module). Empty when the function does not start with a jump
// or the jump stays within its own module.
std::string hook_owner(const void* function);

// Starts exe with the given command line and folder, past hooks on kernel32's CreateProcessW (see
// input_client.cpp). The new process's DLL search prefers System32. Returns ERROR_SUCCESS or the Windows error.
DWORD launch_process(const std::wstring& exe, std::wstring cmdline, const std::wstring& folder, PROCESS_INFORMATION& pi);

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
    void read_consumed(int64_t& x, int64_t& y) const;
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
