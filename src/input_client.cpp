#include "input_client.h"
#include "camera.h"
#include "draw_ahead.h"
#include "hooks.h"
#include <mutex>
#include <algorithm>
#include <cmath>
#include <intrin.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <vector>

namespace r2w {

InputClient g_input;
DrawAhead g_ahead;

int DrawAhead::pause(int64_t now) const {
    if (!(share > 0)) return 1;
    if (!g_input.in_process_active()) return 2;
    if (calibrating) return 3;
    if (!able || now - able > qpc_freq() / 4) return 4;
    if (!follows) return 5;
    if (!trust_x && !(vertical && trust_y && std::isfinite(looks_at(0)))) return 6;
    // The original caps reach at 100 ms. At 26-46 fps input to warp can take 65-110 ms.
    if (reach < qpc_freq() / 1000 || reach > qpc_freq() / 5) return 7;
    return ahead() > 0 ? 0 : 8;
}

const char* DrawAhead::reason(int i) {
    static const char* names[] = {"active", "off", "mouse not read in-process (helper or buffered Raw Input)",
        "calibrating", "warp idle", "camera does not follow the mouse", "sensitivity not measured yet",
        "reach unknown or out of range", "latency setting aims at older input"};
    return names[i];
}

namespace {

using CreateProcessWFn = BOOL(WINAPI*)(LPCWSTR, LPWSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD, LPVOID,
                                       LPCWSTR, LPSTARTUPINFOW, LPPROCESS_INFORMATION);

// An export of a loaded module, read from its export directory: a mod loader can redirect GetProcAddress.
// Forwarded exports are not followed (nullptr).
const void* module_export(HMODULE module, const char* name) {
    const auto* base = reinterpret_cast<const BYTE*>(module);
    if (!base) return nullptr;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!dir.VirtualAddress || !dir.Size) return nullptr;
    const auto* exports = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dir.VirtualAddress);
    const auto* names = reinterpret_cast<const DWORD*>(base + exports->AddressOfNames);
    const auto* ordinals = reinterpret_cast<const WORD*>(base + exports->AddressOfNameOrdinals);
    const auto* functions = reinterpret_cast<const DWORD*>(base + exports->AddressOfFunctions);
    DWORD low = 0, high = exports->NumberOfNames;  // the names are sorted, as the loader's own lookup assumes
    while (low < high) {
        const DWORD mid = low + (high - low) / 2;
        const int order = std::strcmp(name, reinterpret_cast<const char*>(base + names[mid]));
        if (order > 0) {
            low = mid + 1;
        } else if (order < 0) {
            high = mid;
        } else {
            if (ordinals[mid] >= exports->NumberOfFunctions) return nullptr;
            const DWORD rva = functions[ordinals[mid]];
            const bool forwarder = rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size;
            return rva && !forwarder && rva < nt->OptionalHeader.SizeOfImage ? base + rva : nullptr;
        }
    }
    return nullptr;
}

// Where the jumps at the start of a function lead: an import thunk, or an inline hook and its relay
// (MinHook, for example, jumps to a relay next to the target that jumps on to the hook).
const BYTE* follow_jumps(const BYTE* p) {
    __try {
        for (int hop = 0; hop < 4; ++hop) {
            const BYTE* next = nullptr;
            if (p[0] == 0xE9) next = p + 5 + *reinterpret_cast<const int32_t*>(p + 1);  // jmp rel32
            else if (p[0] == 0xEB) next = p + 2 + static_cast<int8_t>(p[1]);             // jmp rel8
            else if (p[0] == 0xFF && p[1] == 0x25)                                       // jmp [rip+rel32]
                next = *reinterpret_cast<const BYTE* const*>(p + 6 + *reinterpret_cast<const int32_t*>(p + 2));
            else if (p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25)                       // rex.W jmp [rip+rel32]
                next = *reinterpret_cast<const BYTE* const*>(p + 7 + *reinterpret_cast<const int32_t*>(p + 3));
            else if (p[0] == 0x48 && p[1] == 0xB8 && p[10] == 0xFF && p[11] == 0xE0)     // mov rax, imm64; jmp rax
                next = *reinterpret_cast<const BYTE* const*>(p + 2);
            else if (p[0] == 0x49 && p[1] == 0xBB && p[10] == 0x41 && p[11] == 0xFF && p[12] == 0xE3)  // mov r11, imm64; jmp r11
                next = *reinterpret_cast<const BYTE* const*>(p + 2);
            if (!next) break;
            p = next;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return p;
}

HMODULE module_at(const void* address) {
    HMODULE m = nullptr;
    return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              static_cast<LPCWSTR>(address), &m) ? m : nullptr;
}

const void* kernelbase_create_process() {
    return module_export(GetModuleHandleW(L"kernelbase.dll"), "CreateProcessW");
}

}  // namespace

std::string hook_owner(const void* function) {
    if (!function) return {};
    const auto* start = static_cast<const BYTE*>(function);
    const BYTE* lands = follow_jumps(start);
    if (lands == start) return {};
    const HMODULE owner = module_at(lands);
    if (!owner) return "allocated memory";
    if (owner == module_at(start)) return {};
    wchar_t path[MAX_PATH * 2];
    const DWORD n = GetModuleFileNameW(owner, path, MAX_PATH * 2);
    if (!n || n >= MAX_PATH * 2) return "an unnamed module";
    const wchar_t* name = path + n;
    while (name > path && name[-1] != L'\\' && name[-1] != L'/') --name;
    return utf8(name);
}

// Overlays hook kernel32's CreateProcessW to load themselves into every child process of the game; the Steam overlay
// does, except for the helpers on its own list. The hidden mouse helper needs no overlay, and an injection that goes
// wrong kills it before wWinMain. Steam's stub calls the LoadLibraryW address that GetProcAddress returned in the game
// process. A mod loader that redirects GetProcAddress there (seen with a proxy winmm.dll in Stellar Blade) sends that
// call into its own DLL, which the child does not have: every child crashed with 0xC0000005, the game's crash
// handler included. KernelBase exports the same documented function (API-set imports, as from onecore.lib, resolve
// to it), and the overlay does not hook that one.
DWORD launch_process(const std::wstring& exe, std::wstring cmdline, const std::wstring& folder, PROCESS_INFORMATION& pi) {
    CreateProcessWFn create = &CreateProcessW;
    if (const void* direct = kernelbase_create_process()) create = reinterpret_cast<CreateProcessWFn>(const_cast<void*>(direct));
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    if (!bytes) return GetLastError();
    std::vector<BYTE> storage(bytes);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes)) return GetLastError();
    // Proxy DLLs in the game's folder (winmm.dll, version.dll and the like) must not load into the helper.
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_PREFER_SYSTEM32_ALWAYS_ON;
    const bool started = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY,
                                                   &policy, sizeof(policy), nullptr, nullptr) &&
                         create(exe.c_str(), cmdline.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                                nullptr, folder.empty() ? nullptr : folder.c_str(), &si.StartupInfo, &pi);
    const DWORD error = started ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    return error;
}

namespace {

// WM_INPUT carries an opaque token. Keep packets available for header queries,
// size probes and repeated reads, including after the game changes registration.
constexpr uintptr_t kTag = 0x5232000000000000ull;
constexpr uintptr_t kTagMask = 0xffff000000000000ull;
constexpr size_t kPackets = 16384;
struct MousePacket {
    RAWINPUT raw{};
    uintptr_t token = 0;
    int64_t qpc = 0;
    int64_t sum_x = 0, sum_y = 0;
    bool decided = false;
};
struct Arrival { int64_t t, x, y; };
struct MouseReader {
    Arrival arrivals[4096]{};
    uint64_t newest = 0;
    ahead::Hand hand;
    RAWINPUTHEADER last_header{};
    uintptr_t pending = 0;
    int64_t posted = 0;
    std::atomic<bool> active{false};
    std::atomic<int64_t> acc_x{0}, acc_y{0}, game_consumed_x{0}, game_consumed_y{0}, last_qpc{0}, events{0};
    std::atomic<int64_t> last_consumed_qpc{0};
    std::atomic<InputShared*> helper{nullptr};
    std::atomic<int64_t> offset_x{0}, offset_y{0};
    std::mutex mutex;  // protects routing and packet reuse, never taken by the presenter
    RAWINPUTDEVICE game{};
    HWND window = nullptr;
    HANDLE thread = nullptr, quit = nullptr;
    bool enabled = false, buffered = false;
    uintptr_t seq = 0, first = 1, took_seq = 0;
    MousePacket packets[kPackets];

    // Called under mutex. A newer prefix includes any reports the game skipped.
    void consume_through(uintptr_t packet_seq, int64_t x, int64_t y) {
        took_seq = packet_seq;
        game_consumed_x.store(x, std::memory_order_relaxed);
        game_consumed_y.store(y, std::memory_order_relaxed);
        last_consumed_qpc = qpc_now();
    }

    void select(bool local) {
        if (!local && !active.load()) return;
        int64_t x, y;
        g_input.read(x, y);
        if (local) {
            acc_x = x;
            acc_y = y;
            consume_through(seq, x, y);
            first = seq + 1;
            last_qpc = 0;
        } else {
            // Anchor the helper's independent counters at the handoff.
            const auto* shared = helper.load();
            offset_x = x - (shared ? shared->acc_x : 0);
            offset_y = y - (shared ? shared->acc_y : 0);
        }
        if (!local) {
            const auto xlead = g_ahead.x.exchange(0), ylead = g_ahead.y.exchange(0);
            if (xlead || ylead) logf(Log::warning, "Draw ahead: mouse released with unreturned counts %lld, %lld", xlead, ylead);
        }
        pending = newest = 0;
        hand = {};
        arrivals[0] = {0, x, y};
        active = local;
    }
} mouse;

decltype(&RegisterRawInputDevices) register_devices = nullptr;
decltype(&GetRawInputData) get_data = nullptr;
decltype(&GetRawInputBuffer) get_buffer = nullptr;

// Leading the game's read after chasmlol/reflex2-framewarp-reshade (MIT), framewarp.cpp:2277-2339.
// At the game's read the pump already has the queued reports. Predict only beyond them.
struct Lead { int64_t x = 0, y = 0; };
// `hand_y`: the vertical counts up to and including the report the game reads now.
Lead lead_target(int64_t now, int64_t hand_y) {
    auto& a = g_ahead;
    const auto& hand = mouse.hand;
    const double second = double(qpc_freq());
    const double since = std::max(0.0, double(now - hand.t) / second), horizon = a.ahead() / second;
    if (a.pause(now) || ahead::rests(hand, since)) return {};
    const auto predict = [&](const ahead::Axis& axis, double scale, double undo) {
        const double unit = std::abs(scale);
        return std::isfinite(scale) && unit > 1e-9 ? ahead::lead(axis, since, horizon, undo / unit, 0.35 / unit) * scale : 0.0;
    };
    const auto counts = [](double turn, double scale) { return std::abs(turn) < 1e-6 ? int64_t(0) : int64_t(std::llround(turn / scale)); };
    Lead result;
    if (a.trust_x) result.x = counts(predict(hand.x, a.yaw, a.undo_yaw), a.yaw);
    const double angle = a.looks_at(hand_y);
    if (a.vertical && a.trust_y && std::isfinite(angle)) {
        // A game throws away motion past its limit, so returning a lead that went there would bounce the view off it.
        // Until the limit is known, stay away from straight up and down.
        float low, high;
        camera::look_limits(low, high);
        const double room = 0.0035;  // 0.2 degrees, for the error of the angle
        const double down = std::max(double(low) + room, -1.4), up = std::min(double(high) - room, 1.4);
        const double turn = predict(hand.y, a.pitch, a.undo_pitch);
        result.y = counts(turn > 0 ? std::clamp(up - angle, 0.0, turn) : -std::clamp(angle - down, 0.0, -turn), a.pitch);
    }
    return result;
}

// ReShade probes WM_INPUT before dispatch, even in menus that ignore it.
// From chasmlol/reflex2-framewarp-reshade (MIT), framewarp.cpp:3425-3452.
bool game_reader(void* caller) {
#ifdef R2W_TEST_READER
    return true;
#else
    thread_local void* previous = nullptr;
    thread_local bool game = false;
    if (previous != caller) {
        MEMORY_BASIC_INFORMATION info{};
        VirtualQuery(caller, &info, sizeof(info));
        auto mod = static_cast<HMODULE>(info.AllocationBase);
        game = mod != self_module() && (info.Type != MEM_IMAGE || !module_export(mod, "ReShadeRegisterAddon"));
        previous = caller;
    }
    return game;
#endif
}

UINT WINAPI on_get_raw_input_data(HRAWINPUT handle, UINT command, LPVOID data, PUINT size, UINT header) {
    const uintptr_t token = reinterpret_cast<uintptr_t>(handle);
    if ((token & kTagMask) != kTag) return get_data(handle, command, data, size, header);
    std::lock_guard<std::mutex> lock(mouse.mutex);
    auto& packet = mouse.packets[token % kPackets];
    if (packet.token != token || !size || header != sizeof(RAWINPUTHEADER) || (command != RID_HEADER && command != RID_INPUT)) {
        SetLastError(ERROR_INVALID_HANDLE);
        return UINT(-1);
    }
    const UINT bytes = command == RID_HEADER ? sizeof(RAWINPUTHEADER) : packet.raw.header.dwSize;
    if (!data) {
        *size = bytes;
        return 0;
    }
    if (*size < bytes) {
        *size = bytes;
        SetLastError(ERROR_INSUFFICIENT_BUFFER);
        return UINT(-1);
    }
    if (command == RID_INPUT && !packet.decided && mouse.active && (token & ~kTagMask) >= mouse.first &&
        game_reader(_ReturnAddress())) {
        packet.decided = true;
        if (mouse.pending == token) mouse.pending = 0;
        auto& m = packet.raw.data.mouse;
        if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
            const Lead target = lead_target(qpc_now(), packet.sum_y);
            m.lLastX += LONG(target.x - g_ahead.x.exchange(target.x));
            m.lLastY += LONG(target.y - g_ahead.y.exchange(target.y));
        }
    }
    std::memcpy(data, &packet.raw, bytes);
    const uintptr_t packet_seq = token & ~kTagMask;
    if (command == RID_INPUT && packet_seq >= mouse.first && packet_seq > mouse.took_seq)
        mouse.consume_through(packet_seq, packet.sum_x, packet.sum_y);
    return bytes;
}

void restore_mouse() {
    if (!mouse.active) return;
    RAWINPUTDEVICE original = mouse.game;
    if (original.hwndTarget && !IsWindow(original.hwndTarget)) original = {1, 2, RIDEV_REMOVE, nullptr};
    if (register_devices(&original, 1, sizeof(original))) mouse.select(false);
}

// Posted WM_INPUT tokens cannot appear in the operating system's buffered
// queue. Return ownership immediately if an engine uses buffered reads.
UINT WINAPI on_get_raw_input_buffer(PRAWINPUT data, PUINT size, UINT header) {
    {
        std::lock_guard<std::mutex> lock(mouse.mutex);
        mouse.buffered = true;
        restore_mouse();
    }
    return get_buffer(data, size, header);
}

BOOL register_mouse(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    if (!mouse.enabled || mouse.buffered || !devices || size != sizeof(RAWINPUTDEVICE) || !count)
        return register_devices(devices, count, size);
    UINT index = count;
    for (UINT i = 0; i < count; ++i)
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == 2) index = i;
    if (index == count) return register_devices(devices, count, size);

    const RAWINPUTDEVICE request = devices[index];
    const DWORD kind = request.dwFlags & (RIDEV_EXCLUDE | RIDEV_PAGEONLY);
    RAWINPUTDEVICE copy[64];
    const bool sink = (request.dwFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)) != 0;
    if (count <= 64 && (!sink || request.hwndTarget) && !(request.dwFlags & RIDEV_REMOVE) && kind != RIDEV_EXCLUDE && kind != RIDEV_PAGEONLY &&
        request.hwndTarget != mouse.window && (!request.hwndTarget || IsWindow(request.hwndTarget))) {
        std::memcpy(copy, devices, count * size);
        copy[index].hwndTarget = mouse.window;
        if (!(request.dwFlags & RIDEV_EXINPUTSINK)) copy[index].dwFlags |= RIDEV_INPUTSINK;
        if (register_devices(copy, count, size)) {
            mouse.game = request;
            mouse.select(true);
            return TRUE;
        }
    }
    // On failure let Windows try the unmodified request. A failed registration
    // leaves the previous target and delivery policy in force.
    const BOOL ok = register_devices(devices, count, size);
    if (ok && request.hwndTarget != mouse.window) mouse.select(false);
    return ok;
}

BOOL WINAPI on_register_raw_input_devices(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    std::lock_guard<std::mutex> lock(mouse.mutex);
    return register_mouse(devices, count, size);
}

// Called with the routing lock held. Readers may ask for the same packet
// repeatedly, and may finish packets out of order.
uintptr_t store_packet(const RAWINPUT& raw, int64_t now) {
    const uintptr_t token = kTag | ++mouse.seq;
    const auto& m = raw.data.mouse;
    if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
        mouse.acc_x += m.lLastX;
        mouse.acc_y += m.lLastY;
        mouse.arrivals[++mouse.newest % 4096] = {now, mouse.acc_x.load(), mouse.acc_y.load()};
        if (!mouse.hand.t || now - mouse.hand.t >= qpc_freq() / 2000)  // an 8 kHz mouse needs no fit per report
            ahead::observe(mouse.hand, [](uint64_t i) { return mouse.arrivals[(mouse.newest - i) % 4096]; },
                           std::min<uint64_t>(mouse.newest, 4095), qpc_freq());
        mouse.last_header = raw.header;
    }
    mouse.packets[token % kPackets] = {raw, token, now, mouse.acc_x.load(), mouse.acc_y.load()};
    mouse.last_qpc = now;
    ++mouse.events;
    return token;
}

uintptr_t settle_packet(int64_t now, WPARAM wp) {
    RAWINPUT raw{};
    raw.header = mouse.last_header;
    raw.header.wParam = wp;
    const uintptr_t token = kTag | ++mouse.seq;
    mouse.packets[token % kPackets] = {raw, token, now, mouse.acc_x.load(), mouse.acc_y.load()};
    return token;
}

void forward_mouse(UINT msg, WPARAM wp, LPARAM lp, bool settle = false) {
    RAWINPUT raw{};
    UINT bytes = sizeof(raw);
    const int64_t now = qpc_now();
    if (!settle && msg == WM_INPUT) {
        const UINT read = get_data(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &bytes, sizeof(RAWINPUTHEADER));
        if (read == UINT(-1) || read < sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE) || raw.header.dwSize != read ||
            raw.header.dwType != RIM_TYPEMOUSE) return;
    }
    std::lock_guard<std::mutex> lock(mouse.mutex);
    if (!mouse.active) return;
    if (settle) {
        if (!mouse.newest || now - mouse.last_qpc < qpc_freq() / 1000 ||
            (mouse.pending && now - mouse.posted < qpc_freq() / 10)) return;
        const auto goal = lead_target(now, mouse.acc_y.load());
        if (goal.x == g_ahead.x && goal.y == g_ahead.y) return;
    }
    HWND target = mouse.game.hwndTarget;
    if (!target) {
        GUITHREADINFO info{sizeof(info)};
        if (!GetGUIThreadInfo(0, &info)) return;
        target = info.hwndFocus ? info.hwndFocus : info.hwndActive;
    }
    DWORD pid = 0;
    if (!target || !GetWindowThreadProcessId(target, &pid) || pid != GetCurrentProcessId()) {
        if (mouse.game.hwndTarget) restore_mouse();
        return;
    }
    if (msg == WM_INPUT_DEVICE_CHANGE) {
        PostMessageW(target, msg, wp, lp);
        return;
    }
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    if (foreground != pid && !(mouse.game.dwFlags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK))) return;
    wp = foreground == pid ? RIM_INPUT : RIM_INPUTSINK;
    if (settle) {
        const auto token = settle_packet(now, wp);
        if (PostMessageW(target, WM_INPUT, wp, LPARAM(token))) {
            mouse.pending = token;
            mouse.posted = now;
            ++g_ahead.settles;
        }
        return;
    }
    raw.header.wParam = wp;
    const uintptr_t token = store_packet(raw, now);
    if (!PostMessageW(target, WM_INPUT, wp, static_cast<LPARAM>(token))) {
        mouse.consume_through(mouse.seq, mouse.acc_x.load(), mouse.acc_y.load());
        restore_mouse();
    }
}

LRESULT CALLBACK mouse_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_INPUT || msg == WM_INPUT_DEVICE_CHANGE) forward_mouse(msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

DWORD WINAPI mouse_thread(void* ready) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    WNDCLASSW wc{};
    wc.hInstance = self_module();
    wc.lpszClassName = L"Reflex2WarpMouse";
    wc.lpfnWndProc = mouse_proc;
    if (RegisterClassW(&wc))
        mouse.window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    SetEvent(static_cast<HANDLE>(ready));
    if (mouse.window) {
        MSG msg{};
        HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        HANDLE waits[] = {mouse.quit, timer};
        for (;;) {
            const bool tick = mouse.active && (g_ahead.x || g_ahead.y || (g_ahead.share > 0 && ms_since(mouse.last_qpc) < 50));
            LARGE_INTEGER due{};
            due.QuadPart = -10000;
            const bool armed = tick && timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            const DWORD wake = MsgWaitForMultipleObjectsEx(armed ? 2 : 1, waits, tick && !armed ? 1 : INFINITE,
                                                          QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (wake == WAIT_OBJECT_0 || wake == WAIT_FAILED) break;
            if (wake == WAIT_TIMEOUT || (armed && wake == WAIT_OBJECT_0 + 1)) forward_mouse(WM_INPUT, 0, 0, true);
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    SetEvent(mouse.quit);
                    break;
                }
                DispatchMessageW(&msg);
            }
        }
        if (timer) CloseHandle(timer);
        DestroyWindow(mouse.window);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    FreeLibraryAndExitThread(wc.hInstance, 0);
    return 0;
}

template<class Fn> bool hook_user32(const char* name, Fn replacement, Fn& original) {
    const auto target = GetProcAddress(GetModuleHandleW(L"user32.dll"), name);
    return hooks::hook_function(reinterpret_cast<void*>(target), reinterpret_cast<void*>(replacement),
                                reinterpret_cast<void**>(&original), name) && original;
}

void start_mouse() {
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ready) return;
    mouse.quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!mouse.quit) {
        CloseHandle(ready);
        return;
    }
    // As for the presenter, keep the module loaded until the message pump
    // exits. Joining a live window thread in DLL_PROCESS_DETACH would deadlock.
    HMODULE owner = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(mouse_thread), &owner)) {
        mouse.thread = CreateThread(nullptr, 0, mouse_thread, ready, 0, nullptr);
        if (mouse.thread) WaitForSingleObject(ready, INFINITE);
        else FreeLibrary(owner);
    }
    CloseHandle(ready);
    if (!mouse.thread) {
        CloseHandle(mouse.quit);
        mouse.quit = nullptr;
        return;
    }
    if (!mouse.window) return;
    static const bool hooked = hook_user32("GetRawInputData", on_get_raw_input_data, get_data) &&
                               hook_user32("GetRawInputBuffer", on_get_raw_input_buffer, get_buffer) &&
                               hook_user32("RegisterRawInputDevices", on_register_raw_input_devices, register_devices);
    if (!hooked) return;
    std::lock_guard<std::mutex> lock(mouse.mutex);
    mouse.enabled = true;
    RAWINPUTDEVICE devices[64];
    UINT count = 64;
    const UINT found = GetRegisteredRawInputDevices(devices, &count, sizeof(RAWINPUTDEVICE));
    if (found == UINT(-1)) return;
    for (UINT i = 0; i < found; ++i) {
        if (devices[i].usUsagePage == 1 && devices[i].usUsage == 2) {
            register_mouse(devices + i, 1, sizeof(RAWINPUTDEVICE));
            break;
        }
    }
}

}  // namespace

bool InputClient::in_process_active() const { return mouse.active.load(); }

void InputClient::read(int64_t& x, int64_t& y) const {
    if (in_process_active()) {
        x = mouse.acc_x;
        y = mouse.acc_y;
    } else {
        const auto* shared = mouse.helper.load();
        x = mouse.offset_x.load() + (shared ? shared->acc_x : 0);
        y = mouse.offset_y.load() + (shared ? shared->acc_y : 0);
    }
}

void InputClient::read_consumed(int64_t& x, int64_t& y, int64_t* lx, int64_t* ly) const {
    // Ignore a stale game baseline while reports arrive without any new reads.
    if (in_process_active() && qpc_ms(mouse.last_qpc.load() - mouse.last_consumed_qpc.load()) <= 150.0) {
        x = mouse.game_consumed_x;
        y = mouse.game_consumed_y;
    } else read(x, y);
    int64_t dx, dy;
    lead(dx, dy);
    x += dx;
    y += dy;
    if (lx) *lx = dx;
    if (ly) *ly = dy;
}

int64_t InputClient::events() const {
    if (in_process_active()) return mouse.events;
    const auto* shared = mouse.helper.load();
    return shared ? shared->events : 0;
}

int64_t InputClient::last_event_qpc() const {
    if (in_process_active()) return mouse.last_qpc;
    const auto* shared = mouse.helper.load();
    return shared ? shared->last_qpc : 0;
}

bool InputClient::start() {
    if (!mouse.thread) start_mouse();
    if (in_process_active()) return true;
    return start_helper();
}

bool InputClient::start_helper() {
    if (shared_) return process_ != nullptr;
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
    {
        std::lock_guard<std::mutex> lock(mouse.mutex);
        mouse.offset_x -= shared_->acc_x;
        mouse.offset_y -= shared_->acc_y;
        mouse.helper = shared_;
    }

    // A helper started by an earlier load of the add-on in this game process may still run: reuse it.
    if (existed && shared_->helper_pid) {
        HANDLE p = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(shared_->helper_pid));
        if (p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT) {
            process_ = p;
            status_ = "waiting for the helper";
            logf(Log::info, "mouse helper already running (pid %d)", shared_->helper_pid);
            return true;
        }
        if (p) CloseHandle(p);
    }

    // Next to the add-on: where its file really is, where the Windows loader lists it (a mod loader may point that at
    // a copy elsewhere, see module_folder), or else in the game's folder.
    const HMODULE self = self_module();
    const std::wstring folders[] = {module_folder(self), listed_module_folder(self), module_folder(nullptr)};
    std::wstring exe, searched;
    for (const std::wstring& folder : folders) {
        if (folder.empty()) continue;
        const std::wstring candidate = folder + L"reflex2warp_input.exe";
        const DWORD attrs = GetFileAttributesW(candidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            exe = candidate;
            break;
        }
        if (searched.find(folder) == std::wstring::npos) searched += (searched.empty() ? L"" : L", ") + folder;
    }
    if (exe.empty()) {
        status_ = "reflex2warp_input.exe is missing (put it next to reflex2warp.addon64)";
        logf(Log::error, "%s; looked in %s", status(), utf8(searched).c_str());
        return false;
    }
    // Name whatever hooks process creation in the game: it explains a helper that crashes on startup.
    const std::string kernel32_hook = hook_owner(module_export(GetModuleHandleW(L"kernel32.dll"), "CreateProcessW"));
    const std::string kernelbase_hook = hook_owner(kernelbase_create_process());
    if (!kernel32_hook.empty() && _stricmp(kernel32_hook.c_str(), "KernelBase.dll") != 0)
        logf(Log::info, "mouse helper: kernel32's CreateProcessW jumps into %s (how overlays load into child processes); "
             "starting the helper through KernelBase", kernel32_hook.c_str());
    if (!kernelbase_hook.empty())
        logf(Log::warning, "mouse helper: KernelBase's CreateProcessW jumps into %s as well", kernelbase_hook.c_str());
    PROCESS_INFORMATION pi{};
    const std::wstring cmd = L"\"" + exe + L"\" " + std::to_wstring(GetCurrentProcessId());
    if (const DWORD error = launch_process(exe, cmd, path_folder(exe), pi)) {
        std::snprintf(exit_status_, sizeof(exit_status_), "launch failed (Windows error %lu)", error);
        status_ = exit_status_;
        logf(Log::error, "mouse helper launch failed (%lu): %s", error, utf8(exe).c_str());
        return false;
    }
    CloseHandle(pi.hThread);
    process_ = pi.hProcess;
    status_ = "starting";
    logf(Log::info, "mouse helper started (pid %lu%s): %s", pi.dwProcessId, kernelbase_create_process() ? ", through KernelBase" : "",
         utf8(exe).c_str());
    return true;
}

void InputClient::suspend() {
    {
        std::lock_guard<std::mutex> lock(mouse.mutex);
        mouse.enabled = false;
        restore_mouse();
    }
    if (mouse.thread) {
        SetEvent(mouse.quit);
        WaitForSingleObject(mouse.thread, INFINITE);
        CloseHandle(mouse.thread);
        CloseHandle(mouse.quit);
        mouse.thread = mouse.quit = nullptr;
        mouse.window = nullptr;
    }
}

void InputClient::stop() {
    suspend();
    mouse.helper = nullptr;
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
    last_beat_ = -1;
    status_ = "stopped";
}

void InputClient::poll() {
    if (in_process_active()) return;
    if (!shared_ && std::strcmp(status_.load(), "not started") == 0) start_helper();
    if (!shared_ || !process_) return;
    const int64_t beat = shared_->heartbeat, now = qpc_now();
    if (beat != last_beat_) {
        last_beat_ = beat;
        last_beat_qpc_ = now;
    }
    const bool ok = beat > 0 && qpc_ms(now - last_beat_qpc_) < 1000.0;
    if (WaitForSingleObject(process_, 0) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(process_, &code)) {
            std::snprintf(exit_status_, sizeof(exit_status_), "exited (code 0x%08lX)", code);
            status_ = exit_status_;
        } else {
            status_ = "exited (code unavailable)";
        }
        logf(Log::warning, "mouse helper %s", status());
        CloseHandle(process_);
        process_ = nullptr;
    } else if (ok) {
        status_ = kRunning;
    } else {
        status_ = "waiting for the helper";
    }
}

}  // namespace r2w
