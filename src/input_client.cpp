#include "input_client.h"
#include <cwchar>
#include <string>

namespace r2w {

InputClient g_input;

bool InputClient::start() {
    if (shared_) return true;
    wchar_t name[64];
    swprintf(name, 64, kInputMappingFormat, static_cast<unsigned long>(GetCurrentProcessId()));
    mapping_ = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(InputShared), name);
    if (!mapping_) {
        status_ = "could not create the shared memory block";
        return false;
    }
    const bool existed = GetLastError() == ERROR_ALREADY_EXISTS;
    shared_ = static_cast<InputShared*>(MapViewOfFile(mapping_, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(InputShared)));
    if (!shared_) {
        status_ = "could not map the shared memory block";
        CloseHandle(mapping_);
        mapping_ = nullptr;
        return false;
    }
    if (!existed || shared_->magic != kInputMagic || shared_->version != kInputVersion) {
        ZeroMemory(shared_, sizeof(InputShared));
        shared_->version = kInputVersion;
        shared_->magic = kInputMagic;
    }
    shared_->quit = 0;

    // A helper started by an earlier load of the add-on in this game process may still run: reuse it.
    if (existed && shared_->helper_pid) {
        HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(shared_->helper_pid));
        if (p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT) {
            process_ = p;
            status_ = "running";
            logf(Log::info, "mouse helper already running (pid %d)", shared_->helper_pid);
            return true;
        }
        if (p) CloseHandle(p);
    }

    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(self_module(), path, MAX_PATH * 2);
    std::wstring exe(path, n);
    exe = exe.substr(0, exe.find_last_of(L"\\/") + 1) + L"reflex2warp_input.exe";
    if (GetFileAttributesW(exe.c_str()) == INVALID_FILE_ATTRIBUTES) {
        status_ = "reflex2warp_input.exe is missing (put it next to reflex2warp.addon64)";
        logf(Log::error, "%s", status_);
        return false;
    }
    std::wstring cmd = L"\"" + exe + L"\" " + std::to_wstring(GetCurrentProcessId());
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        status_ = "could not start reflex2warp_input.exe";
        logf(Log::error, "CreateProcess(reflex2warp_input.exe) failed: %lu", GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    status_ = "starting";
    logf(Log::info, "mouse helper started (pid %lu)", pi.dwProcessId);
    return true;
}

void InputClient::stop() {
    if (shared_) shared_->quit = 1;
    if (process_) {
        CloseHandle(process_);
        process_ = nullptr;
    }
    if (shared_) {
        UnmapViewOfFile(shared_);
        shared_ = nullptr;
    }
    if (mapping_) {
        CloseHandle(mapping_);
        mapping_ = nullptr;
    }
    status_ = "stopped";
}

bool InputClient::alive() {
    if (!shared_) return false;
    const int64_t beat = shared_->heartbeat, now = qpc_now();
    if (beat != last_beat_) {
        last_beat_ = beat;
        last_beat_qpc_ = now;
    }
    const bool ok = beat > 0 && qpc_ms(now - last_beat_qpc_) < 1000.0;
    if (ok) status_ = "running";
    else if (process_ && WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) status_ = "the helper exited (blocked by security software?)";
    else status_ = "waiting for the helper";
    return ok;
}

}  // namespace r2w
