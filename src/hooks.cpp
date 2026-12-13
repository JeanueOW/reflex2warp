#include "hooks.h"
#include "camera.h"
#include "input_client.h"
#include "settings.h"
#include "warp.h"
#include <MinHook.h>
#include <d3d11.h>
#include <d3d12.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace r2w::hooks {

Info g_info;

namespace {

bool g_mh_ready = false;

// ----------------------------------------------------------------------------------------------------
// Helpers
// ----------------------------------------------------------------------------------------------------

bool safe_read(const void* p, void* out, size_t n) {
    __try {
        std::memcpy(out, p, n);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

template <class T>
bool install(void* target, void* detour, T& original, const char* what) {
    if (!target || !g_mh_ready) return false;
    MH_STATUS s = MH_CreateHook(target, detour, reinterpret_cast<void**>(&original));
    if (s != MH_OK && s != MH_ERROR_ALREADY_CREATED) {
        logf(Log::error, "could not hook %s: %s", what, MH_StatusToString(s));
        return false;
    }
    s = MH_EnableHook(target);
    if (s != MH_OK && s != MH_ERROR_ENABLED) {
        logf(Log::error, "could not enable the %s hook: %s", what, MH_StatusToString(s));
        return false;
    }
    logf(Log::info, "hooked %s", what);
    return true;
}

// Streamline structures begin with BaseStructure { next, StructType (a GUID), version }.
bool guid_is(const uint8_t* structure, uint32_t d1, uint16_t d2, uint16_t d3, const uint8_t (&d4)[8]) {
    uint8_t g[16];
    if (!safe_read(structure + 8, g, 16)) return false;
    uint32_t a;
    uint16_t b, c;
    std::memcpy(&a, g, 4);
    std::memcpy(&b, g + 4, 2);
    std::memcpy(&c, g + 6, 2);
    return a == d1 && b == d2 && c == d3 && std::memcmp(g + 8, d4, 8) == 0;
}
constexpr uint8_t kConstantsD4[8] = {0xa9, 0x0c, 0xe0, 0xc4, 0x9e, 0xb2, 0x3a, 0xfe};    // sl::Constants
constexpr uint8_t kResourceTagD4[8] = {0x87, 0xff, 0x1a, 0xf3, 0x84, 0x5b, 0xe6, 0x53};  // sl::ResourceTag
constexpr uint8_t kResourceD4[8] = {0x83, 0x91, 0x13, 0xf8, 0x72, 0x1c, 0x72, 0x61};     // sl::Resource

// ----------------------------------------------------------------------------------------------------
// NGX (_nvngx.dll)
// ----------------------------------------------------------------------------------------------------

using PfnCreate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
using PfnEvaluate = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*,
                                                  PFN_NVSDK_NGX_ProgressCallback);
PfnCreate g_create_orig = nullptr;
PfnEvaluate g_evaluate_orig = nullptr;
std::recursive_mutex g_ngx_mutex;
NgxApi g_api{};
std::atomic<bool> g_api_ready{false};
std::atomic<const NVSDK_NGX_Handle*> g_own_handle{nullptr};
std::atomic<uint32_t> g_render_w{0}, g_render_h{0};

// Feature handles are opaque: which handle belongs to which feature.
struct HandleSlot {
    std::atomic<const void*> handle{nullptr};
    std::atomic<int> feature{-1};
};
HandleSlot g_handles[64];

void remember(const void* h, int feature) {
    for (auto& s : g_handles)
        if (s.handle.load() == h) {
            s.feature = feature;
            return;
        }
    for (auto& s : g_handles) {
        const void* expected = nullptr;
        if (s.handle.compare_exchange_strong(expected, h)) {
            s.feature = feature;
            return;
        }
    }
    auto& s = g_handles[(reinterpret_cast<uintptr_t>(h) >> 4) % 64];
    s.handle = h;
    s.feature = feature;
}
int feature_of(const void* h) {
    for (auto& s : g_handles)
        if (s.handle.load() == h) return s.feature.load();
    return -1;
}

bool is_dlss(int feature) { return feature == NVSDK_NGX_Feature_SuperSampling || feature == NVSDK_NGX_Feature_RayReconstruction; }

NVSDK_NGX_Result NVSDK_CONV hk_create(ID3D12GraphicsCommandList* list, NVSDK_NGX_Feature feature, NVSDK_NGX_Parameter* params,
                                      NVSDK_NGX_Handle** out) {
    NVSDK_NGX_Result r;
    {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        r = g_create_orig(list, feature, params, out);
    }
    if (NVSDK_NGX_SUCCEED(r) && out && *out) {
        remember(*out, static_cast<int>(feature));
        if (is_dlss(feature) && params) {
            unsigned int v = 0;
            int flags = 0;
            if (params->Get(NVSDK_NGX_Parameter_Width, &v) == NVSDK_NGX_Result_Success) g_render_w = v;
            if (params->Get(NVSDK_NGX_Parameter_Height, &v) == NVSDK_NGX_Result_Success) g_render_h = v;
            if (params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &flags) == NVSDK_NGX_Result_Success)
                g_info.dlss_depth_inverted = (flags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) ? 1 : 0;
        }
    }
    return r;
}

NVSDK_NGX_Result NVSDK_CONV hk_evaluate(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params,
                                        PFN_NVSDK_NGX_ProgressCallback callback) {
    if (!handle || !params || handle == g_own_handle.load(std::memory_order_relaxed)) {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        return g_evaluate_orig(list, handle, params, callback);
    }
    int feature = feature_of(handle);
    ID3D12Resource* depth = nullptr;
    if (params->Get(NVSDK_NGX_Parameter_Depth, &depth) != NVSDK_NGX_Result_Success) depth = nullptr;
    if (feature < 0) {
        // Created before the hook was installed: an evaluation with depth and motion vectors is an upscaler.
        ID3D12Resource* motion = nullptr;
        if (params->Get(NVSDK_NGX_Parameter_MotionVectors, &motion) != NVSDK_NGX_Result_Success) motion = nullptr;
        if (depth && motion) {
            feature = NVSDK_NGX_Feature_SuperSampling;
            remember(handle, feature);
        }
    }
    NVSDK_NGX_Result r;
    {
        std::lock_guard<std::recursive_mutex> lock(g_ngx_mutex);
        r = g_evaluate_orig(list, handle, params, callback);
    }
    if (!NVSDK_NGX_SUCCEED(r)) return r;
    if (feature == NVSDK_NGX_Feature_FrameGeneration) {
        unsigned int enable = 1;
        if (params->Get("DLSSG.EnableInterp", &enable) != NVSDK_NGX_Result_Success) enable = 1;
        ++g_info.fg_calls;
        if (enable) g_info.fg_qpc = qpc_now();
    } else if (is_dlss(feature) && depth && list) {
        ++g_info.dlss_calls;
        g_info.dlss_qpc = qpc_now();
        unsigned int bx = 0, by = 0, w = 0, h = 0;
        params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, &bx);
        params->Get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, &by);
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &w);
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &h);
        if (!w || !h) {
            w = g_render_w;
            h = g_render_h;
        }
        int inverted = g_info.dlss_depth_inverted;
        if (inverted < 0) inverted = g_info.sl_depth_inverted;
        if (inverted < 0) inverted = 1;  // most engines that ship DLSS use reversed Z
        // Recorded after DLSS on the same command list: NGX has already replaced the list's descriptor
        // heaps and pipeline state, which the game restores after every evaluation.
        g_warp.on_dlss_depth(list, depth, bx, by, w, h, inverted != 0);
    }
    return r;
}

void install_ngx() {
    HMODULE m = GetModuleHandleW(L"_nvngx.dll");
    if (!m) m = GetModuleHandleW(L"nvngx.dll");
    if (!m) return;
    void* create = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_CreateFeature"));
    void* evaluate = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_EvaluateFeature"));
    void* allocate = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_AllocateParameters"));
    void* destroy = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_DestroyParameters"));
    void* release = reinterpret_cast<void*>(GetProcAddress(m, "NVSDK_NGX_D3D12_ReleaseFeature"));
    if (!create || !evaluate || !allocate || !destroy || !release) {
        static bool logged = false;
        if (!logged) logf(Log::error, "the NGX core has no D3D12 entry points");
        logged = true;
        return;
    }
    const bool c = install(create, reinterpret_cast<void*>(&hk_create), g_create_orig, "NVSDK_NGX_D3D12_CreateFeature");
    const bool e = install(evaluate, reinterpret_cast<void*>(&hk_evaluate), g_evaluate_orig, "NVSDK_NGX_D3D12_EvaluateFeature");
    g_api.create_feature = reinterpret_cast<decltype(g_api.create_feature)>(c ? reinterpret_cast<void*>(g_create_orig) : create);
    g_api.evaluate_feature = reinterpret_cast<decltype(g_api.evaluate_feature)>(e ? reinterpret_cast<void*>(g_evaluate_orig) : evaluate);
    g_api.allocate_parameters = reinterpret_cast<decltype(g_api.allocate_parameters)>(allocate);
    g_api.destroy_parameters = reinterpret_cast<decltype(g_api.destroy_parameters)>(destroy);
    g_api.release_feature = reinterpret_cast<decltype(g_api.release_feature)>(release);
    g_api_ready = true;
    g_info.ngx_hooked = c && e;
}

// ----------------------------------------------------------------------------------------------------
// Streamline (sl.interposer.dll)
// ----------------------------------------------------------------------------------------------------

using PfnSetTag = int (*)(const void* viewport, const void* tags, uint32_t count, void* cmd);
using PfnSetTagForFrame = int (*)(const void* frame, const void* viewport, const void* tags, uint32_t count, void* cmd);
using PfnSetConstants = int (*)(const void* values, const void* frame, const void* viewport);
PfnSetTag g_set_tag_orig = nullptr;
PfnSetTagForFrame g_set_tag_frame_orig = nullptr;
PfnSetConstants g_set_constants_orig = nullptr;

constexpr uint32_t kBufferTypeDepth = 0;        // sl::kBufferTypeDepth
constexpr uint32_t kBufferTypeMotion = 1;       // sl::kBufferTypeMotionVectors
constexpr uint32_t kBufferTypeHudless = 2;      // sl::kBufferTypeHUDLessColor
constexpr uint32_t kBufferTypeUi = 23;          // sl::kBufferTypeUIColorAndAlpha
constexpr uint32_t kBufferTypeUiAlpha = 69;     // sl::kBufferTypeUIAlpha
constexpr uint32_t kLifecycleUntilPresent = 1;  // sl::ResourceLifecycle::eValidUntilPresent
constexpr uint8_t kFrameTokenD4[8] = {0xa8, 0x04, 0x59, 0xb2, 0x06, 0x49, 0x9b, 0x18};  // sl::FrameToken
constexpr uint8_t kViewportD4[8] = {0x99, 0x94, 0xfb, 0xe5, 0x25, 0x69, 0xaa, 0xa4};    // sl::ViewportHandle

// sl::FrameToken has a virtual operator uint32_t() that returns the frame index. With MSVC the vtable
// pointer comes first, then BaseStructure (next, GUID, version).
uint32_t call_token(const void* token) {
    using Fn = uint32_t (*)(const void*);
    const Fn* vtable = *static_cast<const Fn* const*>(token);
    return vtable[0](token);
}
bool token_index(const void* token, uint32_t& index) {
    if (!token || !guid_is(static_cast<const uint8_t*>(token) + 8, 0x830a0f35, 0xdb84, 0x4171, kFrameTokenD4)) return false;
    __try {
        index = call_token(token);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// sl::ViewportHandle: BaseStructure, then the viewport number.
uint32_t viewport_id(const void* viewport) {
    uint32_t v = 0;
    const auto* b = static_cast<const uint8_t*>(viewport);
    if (b && guid_is(b, 0x171b6435, 0x9b3c, 0x4fc8, kViewportD4)) safe_read(b + 32, &v, 4);
    return v;
}

// Every kind of Streamline tag is logged once (what a game hands over tells how its HUD could be found).
std::atomic<uint64_t> g_tag_types_seen[2];
bool first_tag_of_type(uint32_t type) {
    if (type >= 128) return false;
    const uint64_t bit = 1ull << (type & 63);
    return (g_tag_types_seen[type >> 6].fetch_or(bit) & bit) == 0;
}
const char* tag_name(uint32_t type) {
    switch (type) {
        case 0: return "depth";
        case 1: return "motion vectors";
        case 2: return "HUD-less colour";
        case 3: return "upscaler input colour";
        case 4: return "upscaler output colour";
        case 13: return "exposure";
        case 23: return "UI colour and alpha";
        case 53: return "back buffer";
        case 54: return "no-warp mask";
        case 69: return "UI alpha";
        default: return "other";
    }
}

ID3D12Resource* as_texture(void* native) {
    ID3D12Resource* r = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12Resource), reinterpret_cast<void**>(&r)))) return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    if (r && r->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
        r->Release();
        return nullptr;
    }
    return r;
}
ID3D12GraphicsCommandList* as_list(void* native) {
    ID3D12GraphicsCommandList* l = nullptr;
    __try {
        if (FAILED(static_cast<IUnknown*>(native)->QueryInterface(__uuidof(ID3D12GraphicsCommandList), reinterpret_cast<void**>(&l))))
            return nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
    return l;
}

// ReShade.log notes when the HUD-less tag comes with another texture, size or area than before (games may
// tag it once and keep it, or tag a new one when the resolution changes). A limited number of times.
void log_hudless_change(ID3D12Resource* r, uint32_t state, const uint32_t extent[4], uint32_t lifecycle, bool first) {
    static std::mutex mutex;
    static ID3D12Resource* last = nullptr;
    static uint32_t last_extent[4] = {};
    static int logs = 0;
    std::lock_guard<std::mutex> lock(mutex);
    if (r == last && std::memcmp(extent, last_extent, sizeof(last_extent)) == 0) return;
    last = r;
    std::memcpy(last_extent, extent, sizeof(last_extent));
    if (first || ++logs > 20) return;
    const D3D12_RESOURCE_DESC d = r->GetDesc();
    logf(Log::info, "Streamline HUD-less tag: now %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s (%llu HUD-less tags so far)",
         static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
         lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now",
         static_cast<unsigned long long>(g_info.sl_tag_calls.load()));
}

void handle_tags(const void* tags, uint32_t count, void* cmd, bool has_index, uint32_t index) {
    if (!tags || !count || count > 64) return;
    const auto* base = static_cast<const uint8_t*>(tags);
    if (!guid_is(base, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) return;
    // sl::ResourceTag grew over Streamline versions: the stride is the distance to the next tag's GUID.
    size_t stride = 64;
    if (count > 1) {
        stride = 0;
        for (size_t s = 48; s <= 256 && !stride; s += 8)
            if (guid_is(base + s, 0x4c6a5aad, 0xb445, 0x496c, kResourceTagD4)) stride = s;
        if (!stride) return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* tag = base + i * stride;
        const uint8_t* res = nullptr;
        uint32_t type = 0, lifecycle = 0;
        if (!safe_read(tag + 32, &res, 8) || !safe_read(tag + 40, &type, 4) || !safe_read(tag + 44, &lifecycle, 4)) continue;
        if (!res || !guid_is(res, 0x3a9d70cf, 0x2418, 0x4b72, kResourceD4)) continue;
        const bool first = first_tag_of_type(type);
        const bool wanted = type == kBufferTypeHudless || type == kBufferTypeDepth || type == kBufferTypeUi || type == kBufferTypeUiAlpha ||
                            (type == kBufferTypeMotion && g_settings.protect_character && g_settings.warp_movement_third_person);
        if (!wanted && !first) continue;
        uint8_t rtype = 0xFF;
        void* native = nullptr;
        uint32_t state = 0;
        if (!safe_read(res + 32, &rtype, 1) || !safe_read(res + 40, &native, 8) || !safe_read(res + 64, &state, 4)) continue;
        if (rtype != 0 /* eTex2d */ || !native) {
            if (first) logf(Log::info, "Streamline tag: %s (type %u), not a texture, lifecycle %u", tag_name(type), type, lifecycle);
            continue;
        }
        uint32_t extent[4] = {};  // sl::Extent: top, left, width, height
        if (!safe_read(tag + 48, extent, sizeof(extent))) std::memset(extent, 0, sizeof(extent));
        ID3D12Resource* r = as_texture(native);
        if (!r) continue;
        if (first) {
            const D3D12_RESOURCE_DESC d = r->GetDesc();
            char frame[48] = "no frame token";
            if (has_index) std::snprintf(frame, sizeof(frame), "frame %u", index);
            logf(Log::info, "Streamline tag: %s (type %u), %llux%u, format %d, state 0x%X, area %ux%u at %u,%u, %s, %s, %s", tag_name(type), type,
                 static_cast<unsigned long long>(d.Width), d.Height, int(d.Format), state, extent[2], extent[3], extent[1], extent[0],
                 lifecycle == kLifecycleUntilPresent ? "valid until present" : "valid only now", cmd ? "with a command list" : "no command list",
                 frame);
        }
        if (!wanted) {
            r->Release();
            continue;
        }
        ID3D12GraphicsCommandList* list = cmd ? as_list(cmd) : nullptr;
        if (type == kBufferTypeHudless) {
            ++g_info.sl_tag_calls;
            g_info.sl_hudless_qpc = qpc_now();
            log_hudless_change(r, state, extent, lifecycle, first);
        }
        SlTag t;
        t.type = type;
        t.list = list;
        t.resource = r;
        t.state = state;
        t.until_present = lifecycle == kLifecycleUntilPresent;
        std::memcpy(t.extent, extent, sizeof(extent));
        t.has_index = has_index;
        t.index = index;
        g_warp.on_sl_tag(t);
        if (list) list->Release();
        r->Release();
    }
}

int hk_set_tag(const void* viewport, const void* tags, uint32_t count, void* cmd) {
    handle_tags(tags, count, cmd, false, 0);
    return g_set_tag_orig(viewport, tags, count, cmd);
}
int hk_set_tag_for_frame(const void* frame, const void* viewport, const void* tags, uint32_t count, void* cmd) {
    uint32_t index = 0;
    const bool has_index = token_index(frame, index);
    if (has_index) g_info.sl_frame_tokens = true;
    handle_tags(tags, count, cmd, has_index, index);
    return g_set_tag_frame_orig(frame, viewport, tags, count, cmd);
}

// View distance w of a depth value d: w = |b / (d - a)|. From the projection matrix when it is a
// perspective one, otherwise from the near and far planes.
bool linearization(const float* m, float near_plane, float far_plane, int inverted, float& a, float& b) {
    const auto one = [](float v) { return std::fabs(std::fabs(v) - 1.0f) < 1e-3f; };
    const auto zero = [](float v) { return std::fabs(v) < 1e-5f; };
    // Row vectors (clip = v * P): clip.w = z * P[2][3], clip.z = z * P[2][2] + P[3][2].
    // Column vectors (clip = P * v): clip.w = P[3][2] * z, clip.z = P[2][2] * z + P[2][3].
    // Either way d = (P22 z + B) / (C z) with C = +-1, so w = C z = B / (d - P22 / C).
    float c = 0.0f, bb = 0.0f;
    if (one(m[11]) && zero(m[15]) && zero(m[3]) && zero(m[7])) {
        c = m[11];
        bb = m[14];
    } else if (one(m[14]) && zero(m[15]) && zero(m[12]) && zero(m[13])) {
        c = m[14];
        bb = m[11];
    }
    if (c != 0.0f && std::isfinite(m[10]) && std::isfinite(bb) && std::fabs(bb) > 1e-12f) {
        a = m[10] / c;
        b = bb;
        return true;
    }
    if (!(near_plane > 0.0f) || near_plane > 1e30f || inverted < 0) return false;
    if (!std::isfinite(far_plane) || far_plane <= near_plane || far_plane > 1e30f) {  // infinite far plane
        if (inverted != 1) return false;
        a = 0.0f;  // d = n / w
        b = near_plane;
        return true;
    }
    const float n = near_plane, f = far_plane;
    if (inverted) {
        a = -n / (f - n);
        b = n * f / (f - n);
    } else {
        a = f / (f - n);
        b = -n * f / (f - n);
    }
    return true;
}

bool unit(float* v) {
    const float len = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    if (!std::isfinite(len) || len < 0.5f || len > 2.0f) return false;
    for (int i = 0; i < 3; ++i) v[i] /= len;
    return true;
}

std::atomic<uint32_t> g_main_viewport{~0u};

// sl::Constants (Streamline 2.x): BaseStructure (32 bytes), cameraViewToClip +32, clipToPrevClip +224, mvecScale +360, cameraPos +376,
// cameraUp +388, cameraRight +400, cameraFwd +412, cameraNear +424, cameraFar +428, depthInverted (char) +444.
void handle_constants(const void* values, const void* frame, const void* viewport) {
    const auto* b = static_cast<const uint8_t*>(values);
    if (!b || !guid_is(b, 0xdcd35ad7, 0x4e4a, 0x4bad, kConstantsD4)) return;
    // The first viewport with constants is the game's main view.
    const uint32_t vp = viewport_id(viewport);
    uint32_t none = ~0u;
    g_main_viewport.compare_exchange_strong(none, vp);
    if (g_main_viewport.load() != vp) return;
    float proj[16], pos[3], up[3], right[3], fwd[3], planes[2];
    char inverted = 2;
    if (!safe_read(b + 32, proj, sizeof(proj)) || !safe_read(b + 376, pos, sizeof(pos)) || !safe_read(b + 388, up, sizeof(up)) ||
        !safe_read(b + 400, right, sizeof(right)) || !safe_read(b + 412, fwd, sizeof(fwd)) || !safe_read(b + 424, planes, sizeof(planes)) ||
        !safe_read(b + 444, &inverted, 1))
        return;
    ++g_info.sl_constants_calls;
    const auto ok = [](float v) { return std::isfinite(v) && std::fabs(v) < 1e20f; };

    camera::FrameCam c;
    c.qpc = qpc_now();
    c.present = g_warp.present_count();
    c.has_index = token_index(frame, c.index);
    if (c.has_index) g_info.sl_frame_tokens = true;
    if (ok(proj[0]) && ok(proj[5]) && std::fabs(proj[0]) > 0.05f && std::fabs(proj[5]) > 0.05f) {
        c.vfov = 2.0f * std::atan(1.0f / std::fabs(proj[5]));
        c.aspect = std::fabs(proj[5] / proj[0]);
        g_info.sl_vfov = c.vfov;
        g_info.sl_aspect = c.aspect;
        g_info.constants_qpc = c.qpc;
    }
    if (inverted == 0 || inverted == 1) {
        c.inverted = inverted;
        g_info.sl_depth_inverted = inverted;
    }
    c.depth_ok = linearization(proj, planes[0], planes[1], c.inverted, c.lin_a, c.lin_b);
    // Only use 2D, current-to-previous vectors with camera motion, outside a history reset.
    uint8_t flags[3]{};  // cameraMotionIncluded, motionVectors3D, reset
    if (g_settings.protect_character && g_settings.warp_movement_third_person && c.has_index && c.inverted >= 0 &&
        safe_read(b + 445, flags, sizeof(flags)) && flags[0] == 1 && flags[1] == 0 && flags[2] == 0 &&
        safe_read(b + 224, c.clip_to_prev, sizeof(c.clip_to_prev)) && safe_read(b + 360, c.mv_scale, sizeof(c.mv_scale))) {
        c.motion_ok = true;
        for (float v : c.clip_to_prev) c.motion_ok &= ok(v);
        for (float s : c.mv_scale) c.motion_ok &= ok(s) && std::fabs(s) > 1e-8f && std::fabs(s) <= 4.0f;
    }
    if (c.depth_ok) {
        const auto dist = [&](float d) {
            const float w = std::fabs(c.lin_b / (d - c.lin_a));
            return std::isfinite(w) ? w : 3.0e38f;
        };
        c.near_dist = std::min(dist(0.0f), dist(1.0f));
        c.depth_ok = c.near_dist > 0.0f && c.near_dist < 1e6f;
    }
    if (unit(fwd) && unit(right) && unit(up)) {
        // The world's up axis is the one the camera's right vector has (almost) none of.
        const int axis = std::fabs(right[2]) < std::fabs(right[1]) ? 2 : 1;
        g_info.sl_up_axis = axis;
        c.up_axis = axis;
        // Up is the side of that axis the camera's up vector points to (a world may have -y up).
        const float side = up[axis] < 0.0f ? -1.0f : 1.0f;
        c.pitch = std::asin(std::clamp(fwd[axis] * side, -1.0f, 1.0f));
        g_info.sl_pitch = c.pitch;
        c.orientation_ok = true;
        std::memcpy(c.fwd, fwd, sizeof(fwd));
        std::memcpy(c.right, right, sizeof(right));
        std::memcpy(c.up, up, sizeof(up));
    }
    if (ok(pos[0]) && ok(pos[1]) && ok(pos[2]) && std::fabs(pos[0]) < 1e7f && std::fabs(pos[1]) < 1e7f && std::fabs(pos[2]) < 1e7f) {
        c.position_ok = true;
        std::memcpy(c.pos, pos, sizeof(pos));
    }
    camera::on_constants(c);

    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) == 0) {
        logf(Log::info,
             "Streamline camera: %s, vertical FOV %.1f deg, aspect %.3f, depth inverted %d, depth -> distance %s (|%g / (d - %g)|, near %g), "
             "position %s (%g %g %g), forward %s (%.3f %.3f %.3f), viewport %u",
             c.has_index ? "with frame tokens" : "no frame tokens", c.vfov * 57.2958f, c.aspect, c.inverted, c.depth_ok ? "known" : "unknown",
             c.lin_b, c.lin_a, c.near_dist, c.position_ok ? "valid" : "invalid", pos[0], pos[1], pos[2], c.orientation_ok ? "valid" : "invalid",
             fwd[0], fwd[1], fwd[2], vp);
        logf(Log::info, "Streamline camera: projection rows [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g], near %g, far %g", proj[0],
             proj[1], proj[2], proj[3], proj[4], proj[5], proj[6], proj[7], proj[8], proj[9], proj[10], proj[11], proj[12], proj[13], proj[14],
             proj[15], planes[0], planes[1]);
    }
}

int hk_set_constants(const void* values, const void* frame, const void* viewport) {
    handle_constants(values, frame, viewport);
    return g_set_constants_orig(values, frame, viewport);
}

void install_sl() {
    HMODULE sl = GetModuleHandleW(L"sl.interposer.dll");
    if (!sl) return;
    bool any = false;
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetTag")), reinterpret_cast<void*>(&hk_set_tag), g_set_tag_orig, "slSetTag");
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetTagForFrame")), reinterpret_cast<void*>(&hk_set_tag_for_frame),
                   g_set_tag_frame_orig, "slSetTagForFrame");
    any |= install(reinterpret_cast<void*>(GetProcAddress(sl, "slSetConstants")), reinterpret_cast<void*>(&hk_set_constants),
                   g_set_constants_orig, "slSetConstants");
    g_info.sl_hooked = true;  // (tried once; a failure is in the log)
    (void)any;
}

// ----------------------------------------------------------------------------------------------------
// NVIDIA Reflex markers (nvapi64.dll)
// ----------------------------------------------------------------------------------------------------

struct NvMarkerParams {  // NV_LATENCY_MARKER_PARAMS_V1 (nvapi.h)
    uint32_t version;
    uint32_t pad0;
    uint64_t frame_id;
    uint32_t marker_type;
    uint32_t pad1;
    uint64_t rsvd0;
    uint8_t rsvd[56];
};
static_assert(sizeof(NvMarkerParams) == 88, "NV_LATENCY_MARKER_PARAMS layout");
constexpr uint32_t kNvSetLatencyMarkerId = 0xD9984C05u;  // NvAPI_D3D_SetLatencyMarker (nvapi_interface.h)
enum : uint32_t { kSimulationStart = 0, kPresentStart = 4, kInputSample = 6 };

using PfnSetMarker = int (*)(IUnknown*, NvMarkerParams*);
PfnSetMarker g_marker_orig = nullptr;

struct FrameRef {
    std::atomic<uint64_t> frame{0};
    std::atomic<int64_t> x{0}, y{0}, qpc{0};
};
FrameRef g_refs[64];
std::mutex g_present_mutex;
uint64_t g_present_frame = 0;
int64_t g_present_qpc = 0;
std::atomic<bool> g_input_markers{false};  // the game sends SIMULATION_START / INPUT_SAMPLE
thread_local bool t_ignore_markers = false;
thread_local uint64_t t_present_frame = 0;  // the newest PRESENT_START set on this thread
thread_local int64_t t_present_qpc = 0;

bool frame_started(uint64_t frame) { return g_refs[frame % 64].frame.load(std::memory_order_acquire) == frame; }

void on_marker(uint32_t type, uint64_t frame) {
    if (t_ignore_markers) {
        ++g_info.own_thread_markers;
        return;
    }
    ++g_info.marker_calls;
    g_info.marker_qpc = qpc_now();
    if (type == kSimulationStart || type == kInputSample) {
        // (INPUT_SAMPLE comes after SIMULATION_START of the same frame and replaces it)
        g_input_markers = true;
        int64_t x, y;
        g_input.read(x, y);
        FrameRef& r = g_refs[frame % 64];
        r.frame.store(0, std::memory_order_relaxed);
        r.x.store(x, std::memory_order_relaxed);
        r.y.store(y, std::memory_order_relaxed);
        r.qpc.store(qpc_now(), std::memory_order_relaxed);
        r.frame.store(frame, std::memory_order_release);
    } else if (type == kPresentStart) {
        // A present of no frame the game started is another swap chain's.
        if (g_input_markers.load() && !frame_started(frame)) {
            ++g_info.foreign_present_markers;
            return;
        }
        t_present_frame = frame;
        t_present_qpc = qpc_now();
        std::lock_guard<std::mutex> lock(g_present_mutex);
        // A late marker on another worker must not move the shared frame backwards.
        if (ms_since(g_present_qpc) <= 100.0 && int32_t(uint32_t(frame) - uint32_t(g_present_frame)) < 0) return;
        g_present_frame = frame;
        g_present_qpc = t_present_qpc;
    }
}

// An FG worker's thread-local marker can belong to an earlier group of pictures.
uint64_t presented_frame(bool frame_generation) {
    if (!frame_generation && t_present_frame && ms_since(t_present_qpc) <= 100.0 &&
        (!g_input_markers.load() || frame_started(t_present_frame)))
        return t_present_frame;
    std::lock_guard<std::mutex> lock(g_present_mutex);
    return ms_since(g_present_qpc) <= 100.0 ? g_present_frame : 0;
}

bool read_marker(const NvMarkerParams* p, uint32_t& version, uint32_t& type, uint64_t& frame) {
    __try {
        version = p->version;
        type = p->marker_type;
        frame = p->frame_id;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

int hk_set_marker(IUnknown* device, NvMarkerParams* params) {
    uint32_t version = 0, type = 0;
    uint64_t frame = 0;
    if (params && read_marker(params, version, type, frame) && (version >> 16) == 1 && (version & 0xFFFF) >= 24) on_marker(type, frame);
    return g_marker_orig(device, params);
}

void install_markers() {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    if (!nvapi) return;
    auto query = reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
    if (!query) return;
    void* fn = query(kNvSetLatencyMarkerId);
    if (!fn) return;
    g_info.marker_hooked = install(fn, reinterpret_cast<void*>(&hk_set_marker), g_marker_orig, "NvAPI_D3D_SetLatencyMarker");
}

std::wstring g_dlss_folder;

void update_dlss_folder() {
    if (!g_dlss_folder.empty()) return;
    HMODULE m = GetModuleHandleW(L"nvngx_dlss.dll");
    if (!m) return;
    // Where the file really is (a mod loader may list it elsewhere, see module_folder), without the last backslash.
    std::wstring folder = module_folder(m);
    if (!folder.empty()) folder.pop_back();
    g_dlss_folder = folder;
}

}  // namespace

bool init() {
    if (g_mh_ready) return true;
    const MH_STATUS s = MH_Initialize();
    g_mh_ready = s == MH_OK || s == MH_ERROR_ALREADY_INITIALIZED;
    if (!g_mh_ready) logf(Log::error, "MinHook: %s", MH_StatusToString(s));
    return g_mh_ready;
}

void shutdown() {
    if (!g_mh_ready) return;
    MH_DisableHook(MH_ALL_HOOKS);
    MH_Uninitialize();
    g_mh_ready = false;
}

void poll() {
    static int64_t last = 0;
    if (ms_since(last) < 500.0) return;
    last = qpc_now();
    if (!g_api_ready) install_ngx();
    if (!g_info.sl_hooked) install_sl();
    if (!g_info.marker_hooked) install_markers();
    update_dlss_folder();
}

const NgxApi* ngx() { return g_api_ready ? &g_api : nullptr; }

std::recursive_mutex& ngx_mutex() { return g_ngx_mutex; }

void set_own_handle(const NVSDK_NGX_Handle* handle) { g_own_handle = handle; }

void ignore_markers_on_this_thread() { t_ignore_markers = true; }

bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc) {
    for (const FrameRef& r : g_refs) {
        const uint64_t f = r.frame.load(std::memory_order_acquire);
        if (!f || uint32_t(f) != index) continue;
        const int64_t t = r.qpc.load(std::memory_order_relaxed);
        if (ms_since(t) > 500.0) return false;
        acc_x = r.x.load(std::memory_order_relaxed);
        acc_y = r.y.load(std::memory_order_relaxed);
        qpc = t;
        return r.frame.load(std::memory_order_acquire) == f;  // not rewritten meanwhile
    }
    return false;
}

bool present_frame(uint32_t& index, bool frame_generation) {
    const uint64_t f = presented_frame(frame_generation);
    if (!f) return false;
    index = uint32_t(f);
    return true;
}

const wchar_t* dlss_folder() { return g_dlss_folder.c_str(); }

}  // namespace r2w::hooks
