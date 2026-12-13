#pragma once
// Small helpers shared by every part of the add-on.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <cstdint>

namespace r2w {

inline int64_t qpc_now() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return t.QuadPart;
}
inline int64_t qpc_freq() {
    static const int64_t f = [] {
        LARGE_INTEGER t;
        QueryPerformanceFrequency(&t);
        return t.QuadPart;
    }();
    return f;
}
inline double qpc_ms(int64_t ticks) { return double(ticks) * 1000.0 / double(qpc_freq()); }
// Milliseconds since a QPC time stamp (a very large number when the stamp is 0).
inline double ms_since(int64_t stamp) { return stamp ? qpc_ms(qpc_now() - stamp) : 1e12; }

enum class Log { error = 1, warning = 2, info = 3, debug = 4 };
// Writes to ReShade.log (prefixed with "Reflex2Warp: ").
void logf(Log level, const char* fmt, ...);

// The add-on's own module handle (set in DllMain).
HMODULE self_module();

}  // namespace r2w
