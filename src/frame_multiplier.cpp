#include "frame_multiplier.h"
#include "common.h"
#include "hooks.h"
#include "settings.h"
#include <winver.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <vector>

namespace r2w::multiplier {

namespace {

// ----------------------------------------------------------------------------------------------------
// The number in the game's call
// ----------------------------------------------------------------------------------------------------

enum : uint32_t { kOff = 0, kOn = 1, kDynamic = 3 };  // sl::DLSSGMode (2: automatic)

// The start of sl::DLSSGOptions, the same in every version.
struct Options {
    void* next;
    GUID type;
    uint64_t version;
    uint32_t mode;
    uint32_t generated;  // pictures made for each of the game's
};
static_assert(sizeof(Options) == 40, "sl::DLSSGOptions layout");

struct Reply {  // sl::DLSSGState
    void* next = nullptr;
    GUID type = {0xcc8ac8e1, 0xa179, 0x44f5, {0x97, 0xfa, 0xe7, 0x41, 0x12, 0xf9, 0xbc, 0x61}};
    uint64_t version = 3;
    uint64_t memory = 0;
    uint32_t status = 0, smallest = 0, shown = 0;
    uint32_t most_generated = 0;  // (since version 2)
    uint8_t rest[200] = {};
};

using PfnSetOptions = int (*)(const void* viewport, Options* options);
using PfnGetState = int (*)(const void* viewport, Reply* state, const Options* options);
PfnSetOptions g_set_options = nullptr;
PfnGetState g_get_state = nullptr;

std::mutex g_mutex;  // held around the calls: Streamline's functions are not thread safe
std::atomic<int> g_asked{0}, g_most{0};
std::atomic<bool> g_reported{false};  // the plugin said its limit
std::atomic<int> g_sent{0};           // the user's number in the last call (0: the game's own)
std::atomic<int64_t> g_sent_qpc{0};
int g_silent = 0;                     // questions about `most_generated` without an answer

// The game's last call, for refresh().
struct {
    bool ok = false;
    alignas(8) uint8_t viewport[40], options[120];
} g_last;

bool copy(void* to, const void* from, size_t n) {
    __try {
        std::memcpy(to, from, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// The user's number, as far as the card goes. 0: the game's own.
int chosen() {
    const int most = g_most.load(), number = g_settings.fg_multiplier;
    return number >= 2 && most >= 2 ? std::min(number, most) : 0;
}

// 39 (eWarnOutOfVRAM) still means the call took effect.
bool took(int result) { return result == 0 || result == 39; }

// (Asked until it is known, and never again: each call also starts the game's own count of shown pictures anew.)
void ask_most(const void* viewport) {
    Reply reply;
    if (took(g_get_state(viewport, &reply, nullptr)) && reply.most_generated) {
        g_reported = true;
        g_most = int(reply.most_generated) + 1;
    } else if (++g_silent >= 100) g_most = 2;  // a Streamline from before there was more
    if (const int most = g_most.load()) logf(Log::info, "Frame Generation: up to %dx with this card and NVIDIA file", most);
}

int send(const void* viewport, Options* options) {
    Options game;
    if (!copy(&game, options, sizeof(game))) return g_set_options(viewport, options);
    const bool on = game.mode != kOff;
    const int number = on ? chosen() : 0;
    g_asked = on ? int(game.generated) + 1 : 0;
    g_sent = number;
    g_sent_qpc = qpc_now();
    static int logged = 0;
    if (on && number != logged) {
        logged = number;
        logf(Log::info, "Frame Generation: %dx (set to %dx here, the game asks for %dx)", number ? number : g_asked.load(), g_settings.fg_multiplier, g_asked.load());
    }
    int result = -1;
    if (number) {
        Options ours = game;
        ours.generated = uint32_t(number) - 1;
        if (game.mode == kDynamic) ours.mode = kOn;
        if (copy(options, &ours, sizeof(ours))) {
            result = g_set_options(viewport, options);
            copy(options, &game, sizeof(game));
            static bool refused = false;
            if (!took(result) && !refused) {
                refused = true;
                logf(Log::warning, "Frame Generation: %dx was refused (Streamline result %d)", number, result);
            }
        }
    }
    if (!took(result)) result = g_set_options(viewport, options);
    if (took(result) && on && !g_most.load()) ask_most(viewport);
    return result;
}

int hk_set_options(const void* viewport, Options* options) {
    std::lock_guard<std::mutex> lock(g_mutex);
    // The structure's size by its version. A later one may be longer, and structures chained to it may be gone by then.
    Options head{};
    const void* chained = nullptr;
    g_last.ok = copy(&head, options, sizeof(head)) && !head.next && head.version >= 1 && head.version <= 5 &&
                copy(g_last.options, options, head.version == 1 ? 104 : head.version <= 3 ? 112 : 120) &&
                copy(g_last.viewport, viewport, sizeof(g_last.viewport)) && copy(&chained, viewport, sizeof(chained)) && !chained;
    return send(viewport, options);
}

void attach(void* set_options, void* get_state) {
    g_get_state = reinterpret_cast<PfnGetState>(get_state);
    if (!hooks::hook_function(set_options, reinterpret_cast<void*>(&hk_set_options), reinterpret_cast<void**>(&g_set_options), "slDLSSGSetOptions"))
        g_get_state = nullptr;
}

void find_functions() {
    static int tries = 0;
    if (g_get_state) return;
    // Streamline logs every call it cannot answer. Some games load Frame Generation only once it is switched on.
    if (tries >= 20 && !hooks::g_info.fg_calls.load()) return;
    const HMODULE sl = GetModuleHandleW(L"sl.interposer.dll");
    if (!sl || tries >= 40) return;
    ++tries;
    const auto find = reinterpret_cast<int (*)(uint32_t feature, const char* name, void*& function)>(GetProcAddress(sl, "slGetFeatureFunction"));
    constexpr uint32_t kFrameGeneration = 1000;  // sl::kFeatureDLSS_G
    void *set_options = nullptr, *get_state = nullptr;
    if (!find || find(kFrameGeneration, "slDLSSGSetOptions", set_options) || !set_options ||
        find(kFrameGeneration, "slDLSSGGetState", get_state) || !get_state)
        return;
    attach(set_options, get_state);
    tries = 40;
}

// ----------------------------------------------------------------------------------------------------
// NVIDIA's file
// ----------------------------------------------------------------------------------------------------

struct Found {
    std::wstring path;
    uint64_t version = 0;
};
std::atomic<File> g_file{File::unknown};
Found g_newest;

std::string text(uint64_t version) {
    char out[48];
    std::snprintf(out, sizeof(out), "%u.%u.%u", unsigned(version >> 48), unsigned(version >> 32 & 0xFFFF), unsigned(version >> 16 & 0xFFFF));
    return out;
}

// (Not from version.dll, which a mod loader may have replaced.)
uint64_t version_of(const std::wstring& path) {
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeExW(FILE_VER_GET_NEUTRAL, path.c_str(), &unused);
    std::vector<uint8_t> data(size);
    VS_FIXEDFILEINFO* info = nullptr;
    UINT n = 0;
    if (!size || !GetFileVersionInfoExW(FILE_VER_GET_NEUTRAL, path.c_str(), 0, size, data.data()) ||
        !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &n) || n < sizeof(*info))
        return 0;
    return uint64_t(info->dwFileVersionMS) << 32 | info->dwFileVersionLS;
}

// NVIDIA's updater keeps its downloads in versions\<number>\files\<name>.bin.
Found newest_in(const std::wstring& folder) {
    Found newest;
    std::error_code error;
    for (std::filesystem::recursive_directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
        if (it->path().extension() != L".bin") continue;
        const uint64_t version = version_of(it->path().native());
        if (version > newest.version) newest = {it->path().native(), version};
    }
    return newest;
}

// In place of the game's file, which stays next to it under another name.
File place(const Found& newest, const std::wstring& folder) {
    const std::wstring file = folder + L"nvngx_dlssg.dll";
    const uint64_t version = version_of(file);
    if (version >= newest.version) return File::newest;  // it is there and did not help
    if (!version) {
        logf(Log::warning, "Frame Generation: no nvngx_dlssg.dll in %s to put a newer one in place of", utf8(folder).c_str());
        return File::failed;
    }
    std::wstring kept;
    bool moved = false;
    DWORD move_error = ERROR_FILE_EXISTS;
    for (int n = 1; !moved; ++n) {
        kept = folder + L"nvngx_dlssg.old" + (n == 1 ? std::wstring(L".dll") : std::to_wstring(n) + L".dll");
        if (GetFileAttributesW(kept.c_str()) != INVALID_FILE_ATTRIBUTES) continue;
        moved = MoveFileW(file.c_str(), kept.c_str()) != 0;
        move_error = GetLastError();
        if (!moved && move_error != ERROR_FILE_EXISTS && move_error != ERROR_ALREADY_EXISTS) break;
    }
    if (!moved) {
        logf(Log::warning, "Frame Generation: could not keep %s in %s (error %lu)", utf8(file).c_str(), utf8(folder).c_str(), move_error);
        return File::failed;
    }
    if (!CopyFileW(newest.path.c_str(), file.c_str(), FALSE)) {
        const DWORD error = GetLastError();
        MoveFileW(kept.c_str(), file.c_str());
        logf(Log::warning, "Frame Generation: could not put NVIDIA's %s into %s (error %lu)", text(newest.version).c_str(), utf8(folder).c_str(), error);
        return File::failed;
    }
    logf(Log::info, "Frame Generation: NVIDIA's %s from %s is in %s now and counts from the game's next start (%s before, kept as %s)",
         text(newest.version).c_str(), utf8(newest.path).c_str(), utf8(folder).c_str(), text(version).c_str(),
         utf8(kept.substr(folder.size())).c_str());
    return File::placed;
}

void find_file() {
    if (!g_most.load() || !g_reported.load()) return;
    if (g_file == File::unknown) {
        // Loaded under this name from the game's folder or the driver's. Otherwise it is one of the downloads itself.
        const HMODULE loaded = GetModuleHandleW(L"nvngx_dlssg.dll");
        wchar_t path[MAX_PATH], data[MAX_PATH];
        const DWORD n = GetModuleFileNameW(loaded, path, MAX_PATH), m = GetEnvironmentVariableW(L"ProgramData", data, MAX_PATH);
        if (loaded && n && n < MAX_PATH && m && m < MAX_PATH) g_newest = newest_in(std::wstring(data) + L"\\NVIDIA\\NGX\\models\\dlssg");
        const uint64_t version = g_newest.version ? version_of(path) : 0;
        g_file = version && g_newest.version > version ? File::newer : File::newest;
    }
    if (g_file == File::newer && g_settings.fg_multiplier > g_most.load())
        g_file = place(g_newest, module_folder(GetModuleHandleW(L"sl.interposer.dll")));
}

}  // namespace

State state() { return {g_get_state != nullptr, g_asked.load(), g_most.load(), g_file.load()}; }

void poll() {
    find_functions();
    find_file();
}

void refresh() {
    if (!g_asked.load() || (g_most.load() && chosen() == g_sent.load()) || ms_since(g_sent_qpc.load()) < 200.0) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_last.ok) send(g_last.viewport, reinterpret_cast<Options*>(g_last.options));
}

}  // namespace r2w::multiplier
