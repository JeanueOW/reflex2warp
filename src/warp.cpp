#include "warp.h"
#include "camera.h"
#include "flip_pace.h"
#include "frame_generation.h"
#include "hooks.h"
#include "input_client.h"
#include "overlay.h"
#include "settings.h"
#include "shaders.h"
#include "rs.h"

#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <DirectXMath.h>
#include <wrl/client.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <emmintrin.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <shared_mutex>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace r2w {

Warp g_warp;
thread_local bool t_own_commands = false;
thread_local HudDraw t_hud_draw;

const char* hud_source_name(HudSource s) {
    switch (s) {
        case HudSource::streamline: return "Streamline HUD-less tag";
        case HudSource::dlssg: return "DLSS-G UI alpha";
        case HudSource::pattern_final: return "copy before the HUD (game's final texture)";
        case HudSource::pattern_backbuffer: return "copy before the HUD (back buffer)";
        default: return "none";
    }
}

namespace {

// ----------------------------------------------------------------------------------------------------
// Constants
// ----------------------------------------------------------------------------------------------------

constexpr int kSlots = 4;                 // game-queue frames the add-on can have in flight
constexpr UINT kSlotDescriptors = 60;
constexpr int kDepthRing = 5;             // DLSS depth copies: rendered ahead, waiting for their present, being read
constexpr int kDepthEntries = kDepthRing + kSlots;  // grow only if the GPU is still using the usual slots
constexpr UINT kDepthSets = 16;           // descriptor sets for the depth copies recorded into game lists
constexpr UINT kDepthSetSize = 8;
constexpr UINT kDepthBase = kSlots * kSlotDescriptors;
constexpr int kSets = 6;                  // captured pictures handed to the presenter (the GPU may be a few behind;
                                          // DLSS Frame Generation shows several per game frame)
constexpr int kPSlots = 4;                // presenter frames in flight (up to three queued, one being recorded)
constexpr UINT kPSlotDescriptors = 8;
constexpr int kFgHudRing = 3;   // one being read, one ready and one being written
constexpr int kFgHudSlots = kFgHudRing + 2;  // more only while the GPU is frames behind the game
constexpr UINT kFgHudBase = kDepthBase + kDepthSets * kDepthSetSize;
constexpr UINT kFgSpread = 15;            // passes that carry evidence to the next 8 px cell of the HUD
constexpr UINT kFgSetSize = 16;           // t0..t3, u0..u11
constexpr UINT kPresBase = kFgHudBase + kFgHudSlots * kFgSetSize;
constexpr UINT kHeapSize = kPresBase + kPSlots * kPSlotDescriptors;
constexpr UINT kRtvs = kSlots + kPSlots + 2 * kSlots;  // + two per slot: the pictures frame generation made (record_compose)
constexpr UINT kMatrixBytes = 256;        // one set of cameras in a slot's matrix buffer (constant buffer alignment)
constexpr UINT kStamps = 3;               // GPU timestamps of a slot's list: its start, the warp, its end
constexpr int kLatewarpFeature = 15;      // NVSDK_NGX_Feature_Reserved15
constexpr DXGI_FORMAT kWarpFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;  // Latewarp output and UI layer
constexpr DXGI_FORMAT kWarpDepthFormat = DXGI_FORMAT_R32_FLOAT;  // the warp's depth (its own projection)
constexpr DXGI_FORMAT kMaskFormat = DXGI_FORMAT_R8_UNORM;
constexpr DXGI_FORMAT kFgLayerFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthCopyFormat = DXGI_FORMAT_R32_FLOAT;
constexpr D3D12_RESOURCE_STATES kNpsr = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
constexpr D3D12_RESOURCE_STATES kAllSrv = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
constexpr int kProbeColumns = 13, kShoulderColumns = 25, kProbeRows = 9;
constexpr UINT kStatsBytes = (1 + kShoulderColumns * kProbeRows) * sizeof(float);
constexpr UINT kProofBytes = 36;
constexpr UINT kFlowCols = 16, kFlowRows = 10;
struct FlowSample { float u, v, depth; };
static_assert(sizeof(FlowSample) == 12);
constexpr UINT kFlowBytes = kFlowCols * kFlowRows * sizeof(FlowSample);

// Descriptors inside a slot.
enum : UINT {
    kCovSrv = 0,    // t0 finished frame, t1 HUD-less, t2 tagged UI
    kCovUav = 4,    // u0 UI layer, u1 statistics
    kMaskSrv = 8,   // t0 depth, t1 optional motion, t2 current picture, t3 rendered scene
    kMaskUav = 12,  // u0 no-warp mask, u1 optional FG silhouettes
    kBlitSrv = 16,  // t0 warped, t1 UI layer, t2 no-warp mask (graphics tables cover t0..t4)
    kFillUav = 24,  // u0 the warp's depth (filled with the far plane)
    kConvSrv = 28,  // t0 the game's depth
    kConvUav = 32,  // u0 the warp's depth (converted), u1 optional depth probes
    kComposeSrv = 36, // t0 finished, t1 HUD-less, t2 mask, t3 counts, t4 previous mask
    kMatchSrv = 44, // t0 current alpha, t1 previous UI layer, t2 current picture
    kMatchUav = 48, // u0 HUD match counters
    kSplitUav = 52, // u0 near scenery, u1 its proof
    kSplitSrv = 56, // t0 the warp's depth, t1 motion vectors
};
bool slot_descriptor_is_uav(UINT local) {
    return (local >= kCovUav && local < kMaskSrv) || (local >= kMaskUav && local < kBlitSrv) || (local >= kFillUav && local < kConvSrv) ||
           (local >= kConvUav && local < kComposeSrv) || (local >= kMatchUav && local < kSplitSrv);
}

// ----------------------------------------------------------------------------------------------------
// Small helpers
// ----------------------------------------------------------------------------------------------------

DXGI_FORMAT typed_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return DXGI_FORMAT_B8G8R8X8_UNORM;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
        default: return f;
    }
}

// Formats that can be copied into each other (same "typeless" family).
int format_family(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT: return 1;
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: return 2;
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: return 3;
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT: return 4;
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT: return 5;
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT: return 6;
        default: return 1000 + int(f);
    }
}

// Shader-readable view format of a depth buffer (or depth-like texture) DLSS was given.
DXGI_FORMAT depth_srv_format(DXGI_FORMAT f) {
    switch (f) {
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT: return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS: return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS: return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_UNORM: return DXGI_FORMAT_R16_UNORM;
        case DXGI_FORMAT_R16_FLOAT: return DXGI_FORMAT_R16_FLOAT;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// The colour space the game presents in, as DXGI names it.
DXGI_COLOR_SPACE_TYPE dxgi_space(reshade::api::color_space cs, DXGI_FORMAT f) {
    switch (cs) {
        case reshade::api::color_space::srgb: return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        case reshade::api::color_space::scrgb: return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
        case reshade::api::color_space::hdr10_pq: return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
        default:
            return typed_format(f) == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                                      : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    }
}

D3D12_RESOURCE_BARRIER transition(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    return b;
}

void barrier(ID3D12GraphicsCommandList* l, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    const D3D12_RESOURCE_BARRIER b = transition(r, before, after);
    l->ResourceBarrier(1, &b);
}

const char* ngx_result_hint(unsigned r) {
    switch (r) {
        case 0xBAD00001u: return "feature not supported (GPU, driver or OS)";
        case 0xBAD00002u: return "platform error";
        case 0xBAD00004u: return "feature not found: put nvngx_latewarp.dll next to nvngx_dlss.dll and restart the game";
        case 0xBAD00005u: return "invalid parameter";
        case 0xBAD00007u: return "NGX not initialised for this device";
        case 0xBAD00008u: return "unsupported input format";
        case 0xBAD0000Bu: return "unable to initialise the feature";
        case 0xBAD0000Cu: return "driver or feature out of date";
        case 0xBAD0000Du: return "out of GPU memory";
        case 0xBAD00011u: return "denied by NGX";
        default: return "";
    }
}

// ----------------------------------------------------------------------------------------------------
// Shaders (compiled once with the system's d3dcompiler_47.dll)
// ----------------------------------------------------------------------------------------------------

using PfnD3DCompile = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT,
                                       ID3DBlob**, ID3DBlob**);

struct Blobs {
    ComPtr<ID3DBlob> depth_copy, depth_convert, fg_hud, fg_field, fg_gather, fg_settle, fg_spread, fg_mend, fill, coverage, mask, near_mask, near_split, character_mask, character_phase;
    ComPtr<ID3DBlob> match_hud, blit_vs, blit_ps, compose_ps;
    int state = 0;  // 0 not tried, 1 ready, -1 failed
} g_blobs;

bool compile_shaders() {
    if (g_blobs.state) return g_blobs.state > 0;
    g_blobs.state = -1;
    HMODULE m = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto compile = m ? reinterpret_cast<PfnD3DCompile>(GetProcAddress(m, "D3DCompile")) : nullptr;
    if (!compile) {
        logf(Log::error, "d3dcompiler_47.dll could not be loaded from System32");
        return false;
    }
    const auto one = [&](const char* source, const char* name, const char* entry, const char* target, ComPtr<ID3DBlob>& out) {
        ComPtr<ID3DBlob> errors;
        const HRESULT hr = compile(source, std::strlen(source), name, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
                                   out.ReleaseAndGetAddressOf(), errors.GetAddressOf());
        if (FAILED(hr)) {
            logf(Log::error, "shader %s failed to compile (0x%08X): %s", name, unsigned(hr),
                 errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
            return false;
        }
        return true;
    };
    const bool ok = one(shaders::kDepthCopy, "depth_copy", "main", "cs_5_1", g_blobs.depth_copy) &&
                    one(shaders::kFgHud, "fg_hud", "main", "cs_5_1", g_blobs.fg_hud) &&
                    one(shaders::kFgHud, "fg_field", "field", "cs_5_1", g_blobs.fg_field) &&
                    one(shaders::kFgHud, "fg_gather", "gather", "cs_5_1", g_blobs.fg_gather) &&
                    one(shaders::kFgHud, "fg_settle", "settle", "cs_5_1", g_blobs.fg_settle) &&
                    one(shaders::kFgHud, "fg_spread", "spread", "cs_5_1", g_blobs.fg_spread) &&
                    one(shaders::kFgHud, "fg_mend", "mend", "cs_5_1", g_blobs.fg_mend) &&
                    one(shaders::kDepthConvert, "depth_convert", "main", "cs_5_1", g_blobs.depth_convert) &&
                    one(shaders::kFill, "fill", "main", "cs_5_1", g_blobs.fill) &&
                    one(shaders::kCoverage, "coverage", "main", "cs_5_1", g_blobs.coverage) &&
                    one(shaders::kMask, "mask", "main", "cs_5_1", g_blobs.mask) &&
                    one(shaders::kNearMask, "near_mask", "main", "cs_5_1", g_blobs.near_mask) &&
                    one(shaders::kNearSplit, "near_split", "main", "cs_5_1", g_blobs.near_split) &&
                    one(shaders::kCharacterMask, "character_mask", "main", "cs_5_1", g_blobs.character_mask) &&
                    one(shaders::kCharacterMask, "character_phase", "phase", "cs_5_1", g_blobs.character_phase) &&
                    one(shaders::kMatchHud, "match_hud", "main", "cs_5_1", g_blobs.match_hud) &&
                    one(shaders::kBlit, "blit_vs", "vs_main", "vs_5_1", g_blobs.blit_vs) &&
                    one(shaders::kBlit, "blit_ps", "ps_main", "ps_5_1", g_blobs.blit_ps) &&
                    one(shaders::kBlit, "compose_ps", "ps_compose", "ps_5_1", g_blobs.compose_ps);
    g_blobs.state = ok ? 1 : -1;
    return ok;
}

// ----------------------------------------------------------------------------------------------------
// Camera model
// ----------------------------------------------------------------------------------------------------

// Captured with the picture. A queued list may outlive the group that produced it.
struct GameTarget {
    // DLSS Frame Generation: turn the picture to the newest input (fg_view), aimed `earlier` than the warp runs when
    // its group's pictures are presented together and shown apart (fg_earlier).
    bool grouped = false;
    int64_t earlier = 0;
    bool follow = false, move = false;
    int64_t horizon = 0;  // without FG: at most this far past the picture's own input (0: no limit) ...
    float reach = 1.0f;   // ... then this share of the rest of the way to the newest input (the latency setting)
    // Real frame at the end of the group. The source pose interpolates, the
    // input reference does not. Keep both with the queued picture for late updates.
    struct {
        int64_t x = 0, y = 0, qpc = 0;
        float yaw = 0, pitch = 0;  // from this picture's camera to the real one
        int64_t lead_x = 0, lead_y = 0;  // Draw Ahead's part of x and y
    } real;
};

struct CamParams {
    int64_t ref_lead_x = 0, ref_lead_y = 0;  // Draw Ahead's part of ref_x and ref_y
    bool generated = false;
    uint32_t picture_index = 0, picture_place = 0;  // game frame and place in its FG group (ViewTrace)
    int64_t ref_x = 0, ref_y = 0;   // mouse counts the frame was rendered with
    int64_t ref_qpc = 0;            // when they were read (0: unknown)
    int64_t ahead_x = 0, ahead_y = 0;  // how far past ref_qpc Draw Ahead aimed the frame, on each axis (0: it did not)
    bool paired_input = false;      // from this token's camera, never from the present history
    float yaw_per_count = 0.0f;     // radians per count (mouse right = turn right)
    float pitch_per_count = 0.0f;   // radians per count, sign included (mouse down = look down)
    float max_angle = 0.35f;        // radians
    float extra_yaw = 0.0f;         // radians (test setting)
    float pitch0 = 0.0f;            // camera pitch of the rendered frame, radians
    float vfov = 1.0f, aspect = 16.0f / 9.0f;
    float orbit = 0.0f;             // the camera turns around a point this far in front of it (0: around itself)
    bool character_mask = false;    // this picture has a third-person mask, independent of the current settings
    bool depth_pivot = false;       // camera translation could not establish an orbit
    bool missing_subject_depth = false;
    float near_o = 0.1f, far_o = 1000.0f;  // the warp's projection (its depth texture is written with it)
    camera::Pose base;              // the frame's own camera (views that follow the game's camera)
    bool direct = false;            // direct DLSS camera path, without a Streamline frame token
    bool ue4 = false;               // paired view from the game's UE4 view constants
    bool blend_ui = false;          // apply the premultiplied layer after the warp and edge fill
    bool depth = false;             // the warp has real depth for this picture
    bool relative_depth = false;    // DLSS depth ratios only, no view/projection matrices
    int64_t picture_period = 0;     // time between renders, independent of overlay rate
    bool hold_picture = false;      // a DLSS history reset or a brief gap in paired depth
    bool inverted_depth = false;    // native DLSS depth used by the small motion grid
    int64_t first_shown = 0;        // this picture's first refresh, also used for its late updates
    bool grouped = false;           // captured while FG was active, even if the marker was missing
    GameTarget refresh;             // frozen at capture, never read the present thread's group on a refresh
};

// A view to warp a frame to, from its rendered camera: turned `yaw` radians to the right and `pitch` up, its eye
// moved by `eye` (along the rendered camera's right, the world's up, and its forward on the horizontal plane).
struct View {
    float yaw = 0.0f, pitch = 0.0f;
    float eye[3] = {};
    bool valid = false;    // mouse or camera available, including live and predicted views
    bool sampled = false;  // the requested time was covered by input history
    float travel_phase = 0.0f;  // paired or steady travel, separate from the turn horizon
    bool fg_mouse = false;      // this view can be refined from mouse reports alone
    bool live_mouse = false;    // own presentation, turn from this picture's counts to the submission sample
};

// The direction of a view turned `yaw` right and `dpitch` up from the rendered camera (in its frame: x right, y up,
// z forward on the horizontal plane).
DirectX::XMVECTOR view_forward(const CamParams& c, float yaw, float dpitch) {
    const float pt = std::clamp(std::clamp(c.pitch0, -1.5f, 1.5f) + dpitch, -1.5f, 1.5f);
    return DirectX::XMVectorSet(std::sin(yaw) * std::cos(pt), std::sin(pt), std::cos(yaw) * std::cos(pt), 0.0f);
}

// Keep the same point in the scene fixed across a turn. Include the
// shoulder and height offsets when this picture has a verified pivot.
void add_orbit(const CamParams& c, float yaw0, float pitch0, float yaw1, float pitch1, float eye[3]) {
    if (c.orbit <= 0.0f) return;
    using namespace DirectX;
    const auto arm = [&](float yaw, float pitch) {
        const auto forward = view_forward(c, yaw, pitch);
        auto v = XMVectorScale(forward, c.orbit);
        const auto& pivot = c.base.pivot;
        if (pivot.distance > 0) {
            const auto right = XMVectorSet(std::cos(yaw), 0, -std::sin(yaw), 0);
            const auto up = XMVector3Cross(forward, right);
            v = XMVectorAdd(v, XMVectorScale(right, pivot.side * c.base.screen_sign));
            v = XMVectorAdd(v, XMVectorScale(up, pivot.up));
        }
        return v;
    };
    XMFLOAT3 d;
    XMStoreFloat3(&d, XMVectorSubtract(arm(yaw0, pitch0), arm(yaw1, pitch1)));
    eye[0] += d.x;
    eye[1] += d.y;
    eye[2] += d.z;
}

// Within the largest correction.
View clamped(const CamParams& c, View v) {
    v.yaw = std::clamp(v.yaw, -c.max_angle, c.max_angle);
    v.pitch = std::clamp(v.pitch, -c.max_angle, c.max_angle);
    return v;
}

// The two cameras of the view `v`, as Latewarp takes them (row vectors): the rendered picture's world-to-view matrix
// (its camera at the origin), the shown view's, and the projection of both (the warp's depth is written with it).
struct Cameras {
    DirectX::XMMATRIX rendered, target, proj;
};

Cameras view_cameras(const CamParams& c, const View& v) {
    using namespace DirectX;
    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (c.extra_yaw != 0.0f) add_orbit(c, v.yaw, v.pitch, v.yaw + c.extra_yaw, v.pitch, eye);  // the test turn
    const XMVECTOR up = XMVectorSet(0.0f, 1.0f, 0.0f, 0.0f);
    const float near_o = std::max(c.near_o, 1e-5f), far_o = std::max(c.far_o, near_o * 2.0f);
    Cameras k;
    k.proj = XMMatrixPerspectiveFovLH(c.vfov, c.aspect, near_o, far_o);
    k.rendered = XMMatrixLookToLH(XMVectorZero(), view_forward(c, 0.0f, 0.0f), up);
    k.target = XMMatrixLookToLH(XMVectorSet(eye[0], eye[1], eye[2], 0.0f), view_forward(c, v.yaw + c.extra_yaw, v.pitch), up);
    return k;
}

void build_matrix(float out[32], const Cameras& k) {
    using namespace DirectX;
    // Row vectors: target clip -> world -> rendered clip.
    const XMMATRIX m = XMMatrixInverse(nullptr, k.target * k.proj) * (k.rendered * k.proj);
    const XMMATRIX mi = XMMatrixInverse(nullptr, m);
    XMFLOAT4X4 a, b;
    XMStoreFloat4x4(&a, m);
    XMStoreFloat4x4(&b, mi);
    std::memcpy(out, &a, 64);
    std::memcpy(out + 16, &b, 64);
}

void build_matrix(float out[32], const CamParams& c, const View& v) {
    build_matrix(out, view_cameras(c, v));
}

template <size_t N> bool finite_matrix(const float (&m)[N]) {
    for (float x : m)
        if (!std::isfinite(x)) return false;
    return true;
}

// The blit must use exactly the same view as the warp, including the debug turn.
struct FixedView {
    float cameras[64];  // target view, projection, rendered view, projection
    float matrix[32];   // edge blur
};

bool build_fixed(FixedView& out, const Cameras& k) {
    using namespace DirectX;
    const XMMATRIX m[4] = {k.target, k.proj, k.rendered, k.proj};
    for (int i = 0; i < 4; ++i) XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(out.cameras + 16 * i), m[i]);
    if (!finite_matrix(out.cameras)) return false;
    build_matrix(out.matrix, k);
    return finite_matrix(out.matrix);
}

// tomk134's Latewarp notes suggest a cheaper gather for small turns with fixed matrices. The exact
// kernel is runtime-dependent. On 310.7.0 this reduced dotted edges for rotations, but eroded nearby
// objects during translation, including an orbit around an otherwise stationary character.
constexpr float kCleanTurn = 1.9f * 3.14159265f / 180.0f;
constexpr float kCleanShift = 1.5f, kCleanExit = 2.0f;  // estimated pixels of parallax
constexpr float kThirdPersonPivot = 0.3f;

WarpRoute clean_route(const CamParams& c, const View& v, uint32_t height, bool was_clean, FixedView& out) {
    if (!height || !(c.vfov > 0 && c.vfov < 3.14159265f && c.aspect > 0 && c.near_o > 0 && c.far_o > c.near_o) ||
        !std::isfinite(c.far_o) || !std::isfinite(c.aspect) || !std::isfinite(c.pitch0) || !std::isfinite(c.orbit) ||
        !std::isfinite(v.yaw + c.extra_yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return WarpRoute::invalid;

    // Yaw and pitch are rotations about orthogonal axes. Their half-angle cosines multiply.
    const float yaw = v.yaw + c.extra_yaw;
    const float pitch0 = std::clamp(c.pitch0, -1.5f, 1.5f);
    const float pitch = std::clamp(pitch0 + v.pitch, -1.5f, 1.5f) - pitch0;
    if (std::fabs(yaw) >= kCleanTurn || std::fabs(pitch) >= kCleanTurn ||
        std::cos(0.5f * yaw) * std::cos(0.5f * pitch) <= std::cos(0.5f * kCleanTurn)) return WarpRoute::turn;

    float eye[3] = {v.eye[0], v.eye[1], v.eye[2]};
    if (c.extra_yaw != 0.0f) add_orbit(c, v.yaw, v.pitch, yaw, v.pitch, eye);
    const float d2 = eye[0] * eye[0] + eye[1] * eye[1] + eye[2] * eye[2];
    if (d2 > 0) {
        const bool third_person = c.orbit >= kThirdPersonPivot;
        if (third_person && !c.character_mask) return WarpRoute::no_mask;
        // A post halfway to the character can move twice as far as the pivot against distant scenery.
        const float z = third_person ? 0.5f * c.orbit : std::max(g_settings.near_exclude, 4.0f * c.near_o);
        const float limit = (was_clean ? kCleanExit : kCleanShift) * 2.0f * std::tan(0.5f * c.vfov) * z / float(height);
        if (!(d2 <= limit * limit)) return WarpRoute::moving;
    }
    return build_fixed(out, view_cameras(c, v)) ? WarpRoute::clean : WarpRoute::invalid;
}

// Only the thread using the feature updates these counts. The panel can read the last completed
// interval even while opening ReShade pauses the warp.
std::atomic<float> g_route_share[kRoutes] = {-1.0f};
struct RouteHistory {
    int mode = -1;
    int64_t start = 0, last = 0;
    uint64_t next = 0;
    bool clean = false;
    unsigned count[kRoutes] = {}, total = 0;

    bool begin(int setting, uint64_t frame, int64_t now) {
        if (mode != setting || frame != next || now - last > qpc_freq() / 10) {
            *this = {};
            mode = setting;
            start = now;
        }
        return clean;
    }
    void submitted(WarpRoute route, uint64_t frame, int64_t now) {
        clean = route == WarpRoute::clean;
        next = frame + 1;
        last = now;
        ++count[int(route)];
        ++total;
        if (now - start < qpc_freq()) return;
        for (int i = 0; i < kRoutes; ++i) {
            g_route_share[i] = float(count[i]) / float(total);
            count[i] = 0;
        }
        start = now;
        total = 0;
    }
};

void store_matrix(float* dst, const float (&m)[32]) {
    std::memcpy(dst, m, sizeof(m));
    _mm_sfence();
}

bool write_matrix_view(float* dst, const CamParams& c, const View& v) {
    if (!dst) return false;
    float m[32];
    build_matrix(m, c, v);
    const bool finite = finite_matrix(m);
    if (!finite) {
        std::memset(m, 0, sizeof(m));
        for (int i = 0; i < 4; ++i) m[i * 5] = m[16 + i * 5] = 1.0f;
    }
    store_matrix(dst, m);
    if (finite && v.valid && g_ahead.follows && !c.hold_picture) g_ahead.able = qpc_now();
    return finite && v.valid;
}

// The view turned by the mouse, from the counts the frame was rendered with to (x, y).
View mouse_view(const CamParams& c, int64_t x, int64_t y) {
    View v;
    v.valid = true;
    v.yaw = float(x - c.ref_x) * c.yaw_per_count;
    v.pitch = float(y - c.ref_y) * c.pitch_per_count;
    v = clamped(c, v);
    add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    return v;
}

void write_matrix(float* dst, const CamParams& c, int64_t x, int64_t y) { write_matrix_view(dst, c, mouse_view(c, x, y)); }

// ----------------------------------------------------------------------------------------------------
// State
// ----------------------------------------------------------------------------------------------------

// A command list executed on the game's present queue (the warp in the game's frames, or a capture).
struct Slot {
    // Keep only the last write before the fence. A slot may be rewritten many times.
    int64_t ahead_time = 0, ahead_lag = 0;
    View ahead_view{};
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;  // recorded through (ReShade's proxy when the device is wrapped)
    ID3D12CommandList* exec = nullptr;        // executed on the native queue (the native list behind `list`)
    ComPtr<ID3D12Resource> matrix;            // Latewarp.MatrixBuffer, upload heap, persistently mapped
    float* matrix_ptr = nullptr;
    ComPtr<ID3D12Resource> stats, readback, near_score;
    bool near_pending = false;
    uint64_t fence_value = 0;
    bool stats_pending = false;
    int64_t probe_qpc = 0, probe_shot = 0;
    bool probe_shoulders = false;
    float probe_near = 0, probe_far = 0;
    uint32_t stats_pixels = 0;
    uint32_t stats_index = 0;
    bool stats_native = false, stats_draw = false;
    HudSource stats_source = HudSource::none;  // where the measured frame's HUD-less picture came from
    ComPtr<ID3D12Resource> held[9];           // game resources this slot's list reads
    std::mutex cam_mutex;
    CamParams cam;
    GameTarget target;
    // Per-slot fences: a later picture on another queue must never open this
    // one's gate. Armed only for a live FG mouse correction, under cam_mutex.
    struct {
        ComPtr<ID3D12Fence> ready, go;
        uint64_t value = 0;
        int64_t armed = 0;
        float yaw = 0, pitch = 0;  // compare with submission without reading the upload heap
        bool unavailable = false;
    } gate;
    std::atomic<bool> active{false};          // the latch thread keeps the matrix current
    // Frame Generation: the times of this slot's picture, and the present queue's wait for `go` between the finished
    // picture and its Present (fg::Pace). Under cam_mutex. Read when the slot is used again.
    struct {
        ComPtr<ID3D12Fence> go;
        uint64_t value = 0, fence = 0;  // of `go`, and of g_dev.fence when the picture is done
        int64_t armed = 0, due = 0;     // held since (0: not held), and until
        int64_t read_due = 0;           // the mouse is not read before this
        int64_t handed = 0, ready = 0, read = 0, done = 0;  // handed over, GPU free for it, mouse read, finished
        bool generated = false, unavailable = false;
    } show;
    std::atomic<bool> showing{false};         // the latch thread still has to note its end or let it go
    bool timed = false;                       // its GPU timestamps are waiting in the readback buffer
};

struct Dev {
    ID3D12Device* native = nullptr;  // ReShade's native device (not owned)
    ComPtr<ID3D12Device> dev;        // the device the game's NGX calls use
    bool proxy = false;
    ComPtr<ID3D12Fence> fence;       // signalled on the game's present queue
    HANDLE fence_event = nullptr;
    ComPtr<ID3D12QueryHeap> ts_heap;    // kStamps for each slot, for the log
    ComPtr<ID3D12Resource> ts_readback;
    uint64_t ts_freq = 0;               // of the present queue (0: not asked yet)
    uint64_t ts_gpu = 0, ts_cpu = 0;     // the same moment on the present queue's clock and as a QPC value
    uint64_t fence_next = 0;
    ID3D12CommandQueue* fence_queue = nullptr;  // identity only, never dereferenced
    bool fence_failed = false;
    std::atomic<bool> removed{false};
    ComPtr<ID3D12Resource> depth_progress;
    const volatile uint32_t* depth_done = nullptr;
    UINT depth_marker_support = 0;
    ComPtr<ID3D12DescriptorHeap> heap, rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu0{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu0{};
    UINT inc = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv0{};
    UINT rtv_inc = 0;
    ComPtr<ID3D12RootSignature> cs_rs, fg_rs, gfx_rs;
    ComPtr<ID3D12PipelineState> pso_depth_copy, pso_depth_convert, pso_fill, pso_coverage, pso_mask, pso_near_mask, pso_near_split, pso_blit, pso_compose;
    ComPtr<ID3D12PipelineState> pso_character_mask, pso_character_phase, pso_fg_hud, pso_fg_field, pso_fg_gather, pso_fg_settle, pso_fg_spread, pso_fg_mend, pso_match_hud;
    DXGI_FORMAT blit_format = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT compose_format = DXGI_FORMAT_UNKNOWN;  // (pso_compose was made for it; null when it could not be)
    ComPtr<ID3D12Resource> zeros;
    Slot slots[kSlots];
    int next_slot = 0;
    std::atomic<bool> ready{false};
};
Dev g_dev;
std::shared_mutex g_dev_lock;  // exclusive while the device objects are created or destroyed

// A captured game frame, warped by the presenter for every display refresh until the next one is ready.
struct Set {
    ComPtr<ID3D12Resource> color, ui, mask, depth;  // what Latewarp moves, the HUD layer, the weapon mask, the warp's depth
    ComPtr<ID3D12Resource> flow_readback;           // written on the capture queue, read once after ready
    bool has_flow = false;
    uint64_t ready = 0;                             // g_dev.fence value that completes the capture (0: none yet)
    uint64_t last_read = 0;                         // g_pres.fence value of the last presenter frame reading it
    uint64_t seq = 0;                               // publication number (0: never published, or being rewritten)
    CamParams cam;
    bool hud = false, masked = false;
    uint64_t frame = 0;
};

// The view matrix can carry reliable angles but no usable orbital translation.
// At the same screen height a raised subject should be closer than both sides.
// Keep one distance per row so a wide base cannot outweigh a narrow torso.
float subject_distance(const float* grid, float near_o, float far_o, float tracked = 0, bool shoulders = false) {
    const int columns = shoulders ? kShoulderColumns : kProbeColumns;
    float rows[kProbeRows];
    int count = 0, matches = 0;
    for (int y = 0; y < kProbeRows; ++y) {
        const float* row = grid + columns * y;
        const float back = std::min(std::max(row[0], row[1]), std::max(row[columns - 2], row[columns - 1]));
        float candidates[kShoulderColumns - 4];
        int n = 0;
        bool central = false, match = false;
        for (int i = 2; i < columns - 2; ++i) {
            const float z = row[i];
            if (!(z >= std::max(kThirdPersonPivot, 4 * near_o) && z < far_o * 0.8f)) continue;
            const bool mid = std::abs(i - columns / 2) <= (shoulders ? 6 : 2);
            if (mid && std::fabs(z - tracked) < tracked * 0.16f && z * 1.09f < back) match = true;
            if (!(z * 1.15f < back)) continue;
            central |= mid;
            candidates[n++] = z;
        }
        matches += match;
        if (!central && n < 2) continue;
        std::sort(candidates, candidates + n);
        rows[count++] = candidates[n / 2];
    }
    if (count >= 3) {
        std::sort(rows, rows + count);
        const float median = rows[count / 2];
        int support = 0;
        for (int i = 0; i < count; ++i) support += std::fabs(rows[i] - median) < median * 0.20f;
        if (support >= 3 && (matches < 2 || std::fabs(median - tracked) < tracked * 0.25f)) return median;
    }
    // Partial silhouettes can support an existing distance, never acquire or move it.
    return matches >= 2 ? tracked : 0.0f;
}

struct DepthPivot {
    int64_t shot = 0, last = 0, confirmed = 0;
    float radius = 0, candidate = 0;

    float tracked(int64_t id, int64_t t) const {
        return shot && id == shot && t >= confirmed && t - confirmed <= qpc_freq() / 5 ? radius : 0.0f;
    }

    void observe(int64_t id, int64_t t, float sample) {
        if (!id || t <= last) return;
        if (shot != id || t - last > qpc_freq() / 4) *this = {};
        shot = id;
        last = t;
        radius = tracked(id, t);
        if (sample > 0 && radius > 0 && std::fabs(sample - radius) < radius * 0.25f) {
            // Limit distance noise from idle animation and quantised, upscaled depth.
            radius += std::clamp((sample - radius) * 0.15f, -0.015f * radius, 0.015f * radius);
            confirmed = t;
        } else if (sample > 0 && candidate > 0 && std::fabs(sample - candidate) < candidate * 0.15f) {
            radius = (candidate + sample) * 0.5f;
            confirmed = t;
        }
        candidate = sample;
    }

    float get(int64_t id, int64_t t) const {
        return shot && id == shot && t >= last && t - last <= qpc_freq() / 4 &&
               t - confirmed <= qpc_freq() / 3 ? radius : 0.0f;
    }
    float get(const camera::FrameCam& c) const { return get(c.shot, c.qpc); }
};

// A single status snapshot can miss brief losses of protection during a pan.
struct ProtectionStats {
    int total = 0, masked = 0, held = 0, no_depth = 0, drops = 0, gap = 0, longest = 0;
    int64_t shot = 0;
    bool acquired = false;

    void record(int64_t id, bool enabled, bool depth, bool mask, bool holding) {
        if (shot != id || !enabled) {
            shot = id;
            acquired = false;
            gap = 0;
        }
        if (!enabled || !id) return;
        ++total;
        no_depth += !depth;
        if (mask) {
            ++masked;
            held += holding;
            acquired = true;
            gap = 0;
        } else if (acquired) {
            if (!gap) ++drops;
            longest = std::max(longest, ++gap);
        }
    }

    void report() {
        if (!total) return;
        logf(Log::info, "automatic foreground: mask %d/%d, held distance %d, missing depth %d, interruptions %d, longest gap %d pictures",
             masked, total, held, no_depth, drops, longest);
        total = masked = held = no_depth = drops = longest = 0;
    }
};

struct Frame {
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    ComPtr<ID3D12Resource> bb_copy;            // the finished frame
    ComPtr<ID3D12Resource> hud[2];             // HUD-less captures
    ComPtr<ID3D12Resource> ui, out, mask, depth;  // warp in the game's frames
    ComPtr<ID3D12Resource> gen;                // warp in the game's frames: what Latewarp moves of a picture frame generation made
    Set sets[kSets];                           // own presentation
    // Difference masks carry only coverage. For translucent DLSS-G layers
    // retain the blend coefficients to separate each picture's own colours.
    ComPtr<ID3D12Resource> fg_color, fg_depth, last_ui, previous_ui, mask_count;
    ComPtr<ID3D12Resource> fg_layer;
    ComPtr<ID3D12Resource> previous_layer;
    uint32_t render_index = 0;
    bool render_ok = false, streamline_alpha = false;
    bool layer_valid = false, layer_paired = false, color_sdr = false;
    uint32_t mask_slot = 0, previous_index = 0;
    bool previous_ok = false;
    int64_t mask_time = 0;  // most recent picture of the mask's own group, never extended by reuse
    ComPtr<ID3D12Resource> fg_character;  // computed with fg_depth before the game's motion texture can be reused
    ComPtr<ID3D12Resource> fg_silhouettes;
    uint32_t character_phases = 0;
    // First person: which of the near pixels are scenery, not the weapon (kNearSplit), from one game frame to the next.
    ComPtr<ID3D12Resource> scenery, near_proof;
    bool near_turn = false;
    // Where the held ones are in the generated pictures of game frame `paths_index`: a bit for each picture.
    ComPtr<ID3D12Resource> paths;
    uint32_t paths_index = 0, paths_pictures = 0;
    bool character_ok = false, character_motion = false;
    bool color_ok = false, depth_ok = false, last_ui_ok = false, native_ui = false, draw_ui = false;
    int64_t scene_tag = 0, color_time = 0;
    int64_t fg_input_time = 0;   // actual DLSS-G sample time, never refreshed by reuse
    uint32_t fg_input_index = 0;
    bool fg_input_matched = false;
    uint32_t color_index = 0, depth_index = 0, mask_index = 0;  // the game frame each snapshot belongs to
    float depth_near = 0, depth_far = 0;
    DepthSource depth_source = DepthSource::none;
    int64_t depth_eval = 0;
    camera::FrameCam depth_camera;  // original camera, never the interpolated pose
    DepthPivot depth_pivot;
    int64_t relative_shot = 0, relative_time = 0;
    uint64_t relative_frame = 0;
    bool relative_inverted = false;
    ProtectionStats protection;
};
Frame g_frame;

// HUD-less captures. g_hud_mutex guards g_frame.hud and the bookkeeping writes.
std::mutex g_hud_mutex;
std::atomic<int> g_hud_latest{-1};
std::atomic<uint64_t> g_hud_frame[2];
std::atomic<int> g_hud_source[2];
std::atomic<uint64_t> g_captures[5];

// Owned by the add-on. Guarded by g_hud_mutex, like the frame dimensions.
// An invalidated entry still owns its descriptors until both queues retire.
struct FgHudEntry {
    ComPtr<ID3D12Resource> scene, layer, repaired;
    uint32_t index = 0, ticket = 0;
    int64_t time = 0;
    uint64_t read_until = 0;
    bool matched = false, paired = false;
};
FgHudEntry g_fg_hud[kFgHudSlots];
struct FgRepair {
    ID3D12Resource* tag = nullptr;  // compared only
    ComPtr<ID3D12Resource> ui;
    int64_t time = 0;
    // The step across the outline of solid UI (kFgHud), one after the other on DLSS-G's queue. `zero` clears it.
    ComPtr<ID3D12Resource> steps, zero;
    // What moves with the world in the HUD (kFgHud), from one evaluation to the next: always unordered access.
    ComPtr<ID3D12Resource> hud[2], world[2], evidence, things;
    int newest = 0;
    int64_t tracked = 0;
} g_fg_repair;
std::atomic<uint64_t> g_fg_hud_copies{0}, g_fg_hud_busy{0}, g_fg_hud_rejected{0}, g_fg_hud_tracked{0};

// Either valid until present or copied into a texture we own at tag time.
struct TagEntry {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    uint32_t extent[4] = {};  // top, left, width, height
    bool has_index = false;
    uint32_t index = 0;
    uint64_t tag_batch = 0;   // legacy tags adjacent to a particular Streamline camera
    uint64_t present = 0;     // g_presents when it was tagged
    int64_t qpc = 0;
    int64_t scene_tag = 0;    // exact tag that preceded the finished UI draw, even if tokens repeat
    bool stale = false;       // (pick_tag's result) tagged more than a couple of frames ago
    bool snapshot = false;
    uint64_t read_until = 0;
};
constexpr int kTagRing = 8;
struct TagRing {
    // Keep the normal tag history intact when the game switches lifetimes.
    TagEntry e[kTagRing + kSlots];
    int next = 0;
};
std::mutex g_tags_mutex;
TagRing g_tags_hudless, g_tags_draw, g_tags_depth, g_tags_motion, g_tags_ui, g_tags_alpha;
std::atomic<int64_t> g_sl_depth_qpc{0};
std::atomic<int64_t> g_snapshot_depth_qpc{0};

struct DepthEntry {
    ComPtr<ID3D12Resource> tex;
    ComPtr<ID3D12Resource> flow, vectors;
    bool has_flow = false, has_vectors = false, reset = false;
    int64_t eval_qpc = 0;
    uint32_t tex_w = 0, tex_h = 0, w = 0, h = 0;
    bool inverted = true;
    uint64_t frame = ~0ull;
    int64_t camera_qpc = 0;
    // The newest Reflex PRESENT_START frame when the evaluation was recorded. A game evaluates frame N's DLSS
    // after presenting frame N-1 and before presenting N: with frame generation, that is the depth of every picture
    // of group N (depth_copy_for).
    uint32_t after_present = 0;
    bool has_after = false;
    uint32_t ticket = 0;       // MARKER_OUT recorded after the last depth/motion barrier
    uint64_t read_until = 0;   // present queue fence of the last consumer
};
std::mutex g_depth_mutex;
DepthEntry g_depth[kDepthEntries];
int g_depth_latest = -1, g_depth_next = 0;
UINT g_depth_set_next = 0;
std::atomic<uint64_t> g_depth_busy{0};

// The DLSS callback records commands, it does not submit them. The FG present
// queue can run independently, even before the game submits that list.
bool copy_written(int k, uint32_t ticket) {
    return ticket && g_dev.depth_done && g_dev.depth_done[k] == ticket;
}
// A picture of game frame N is presented on the GPU only after frame N was rendered and interpolated, so work on the
// present queue may read N's own copies although the CPU does not see them finished yet. The frame must be certain.
bool ordered_copy(uint32_t ticket, uint32_t index, uint32_t presented, bool exact) {
    return ticket && exact && index == presented;
}
bool depth_written(int k) {
    return copy_written(k, g_depth[k].ticket);
}

// Only after all output transitions. A recorded list may not yet be submitted.
uint32_t mark_copy(ID3D12GraphicsCommandList2* list, int k) {
    uint32_t ticket = g_dev.depth_done[k] + 1;
    if (!ticket) ticket = 1;
    const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER mark{
        g_dev.depth_progress->GetGPUVirtualAddress() + sizeof(uint32_t) * k, ticket};
    constexpr auto mode = D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT;
    list->WriteBufferImmediate(1, &mark, &mode);
    return ticket;
}

// Under g_depth_mutex. Never overwrite a descriptor or texture while either
// the game is still writing it or the present queue is still sampling it.
int free_depth_slot(uint64_t done) {
    if (done == UINT64_MAX) return -1;
    for (int i = 0; i < kDepthEntries; ++i) {
        const int k = i < kDepthRing ? (g_depth_next + i) % kDepthRing : i;
        const auto& e = g_depth[k];
        if (e.read_until > done || (e.ticket && !depth_written(k))) continue;
        if (k < kDepthRing) g_depth_next = (k + 1) % kDepthRing;
        return k;
    }
    return -1;
}

std::mutex g_ngx_dev_mutex;
ComPtr<ID3D12Device> g_ngx_device;  // the device of the command lists the game hands to NGX
std::atomic<bool> g_reset_requested{false};

struct LatewarpFeature {
    NVSDK_NGX_Parameter* params = nullptr;
    NVSDK_NGX_Handle* handle = nullptr;
    uint32_t w = 0, h = 0;
    int64_t retry_qpc = 0;
    unsigned frame_id = 0;
    unsigned last_error = 0;
    char status[256] = "not created yet";
    FixedView fixed = {};  // stable addresses for the runtime's four camera parameters
    RouteHistory routes;
    bool fixed_failed = false;
} g_lw;  // used by one thread at a time: the present thread (in the game's frames) or the presenter

void reset_routes() {
    g_lw.routes = {};
    g_route_share[0] = -1.0f;
}

std::mutex g_grave_mutex;
std::vector<std::pair<uint64_t, ComPtr<ID3D12Resource>>> g_grave;  // released some presents later

std::atomic<uint64_t> g_presents{0};
std::mutex g_status_mutex;
WarpStatus g_status;
bool g_calibrating = false;
int64_t g_calib_x0 = 0;
char g_calib_result[128] = "";
int64_t g_hist_lx[32]{}, g_hist_ly[32]{};
int64_t g_hist_x[32] = {}, g_hist_y[32] = {}, g_hist_qpc[32] = {};
// One per input picture, including generated pictures. Count only after a successful submission
// (and Present on the presenter thread). A repeat can be the first refresh with a usable view.
std::atomic<uint64_t> g_frames_warped{0};
struct PictureWarp {
    bool counted = false;
    void submitted(const CamParams& cam, bool valid_view) {
        if (counted || cam.hold_picture || cam.missing_subject_depth || !valid_view) return;
        counted = true;
        ++g_frames_warped;
    }
};
float g_last_coverage = -1.0f;
uint64_t g_hud_untrusted_until = 0;
// HUD-less pictures (by source) that have kept a real HUD in place: when more of the screen than the limit differs
// from one of them, a menu or another large UI is on screen (not a picture that does not match).
bool g_hud_proven[4] = {};
constexpr float kRealHud = 0.005f;  // less: no HUD at all (or the "HUD-less" picture is the finished frame)
uint64_t g_big_ui_until = 0;        // (frame) Frame Warp pauses: a menu or another large UI on screen
bool g_latewarp_dll = false;
std::atomic<float> g_game_fps{0.0f};  // also read by the presenter's input horizon
float g_picture_fps = 0.0f;

thread_local bool t_want_native_list = false;
thread_local ID3D12GraphicsCommandList* t_native_list = nullptr;

// What the game's present thread hands the presenter (guarded by g_sets_mutex, as are g_frame.sets).
struct Publication {
    HWND hwnd = nullptr;
    uint32_t w = 0, h = 0;
    int fps_cap = 0;
    bool grouped = false;
    int queued_frames = 1;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;  // typed
    DXGI_COLOR_SPACE_TYPE space = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    int64_t wanted_until = 0;  // QPC; the overlay is shown until then (0: hidden)
    char hide_reason[192] = "waiting for the game";
    int latest = -1;           // newest captured set (the GPU may still be rendering it)
    int reading = -1;          // the set the presenter shows
    uint64_t generation = 0;   // the sets were recreated
    uint64_t seq = 0;          // the last publication number
    uint64_t discard_through = 0;  // never show a picture from before a pause
};
std::mutex g_sets_mutex;
Publication g_pub;

// The presenter: its own native queue, command lists, and the overlay (owned by its thread).
struct PSlot {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ID3D12CommandList* exec = nullptr;
    ComPtr<ID3D12Resource> matrix;
    float* matrix_ptr = nullptr;
    uint64_t fence_value = 0;
    ComPtr<ID3D12Resource> held[4];
    std::mutex cam_mutex;
    CamParams cam;
    int64_t target = 0;  // when the frame is meant to be seen (QPC): the latch aims there, or at the present if later
    std::atomic<bool> active{false};
    int64_t submitted = 0;  // ExecuteCommandLists (QPC)
    bool timed = false;     // its GPU timestamps are waiting in the readback buffer
};
struct Pres {
    ComPtr<ID3D12CommandQueue> queue;  // native, high priority
    bool low_latency = false;          // created with the setting for NVIDIA's low-latency queue hint on
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event = nullptr;
    uint64_t fence_next = 0;
    PSlot slots[kPSlots];
    int next = 0;
    ComPtr<ID3D12Resource> out;
    uint32_t out_w = 0, out_h = 0;
    ComPtr<ID3D12PipelineState> pso;
    DXGI_FORMAT pso_format = DXGI_FORMAT_UNKNOWN;
    // GPU timestamps of each frame's work (start, end): how long the GPU lets it wait while the game keeps it busy.
    ComPtr<ID3D12QueryHeap> ts_heap;
    ComPtr<ID3D12Resource> ts_readback;  // kPSlots * 2 values
    uint64_t ts_freq = 0;
    uint64_t cal_gpu = 0, cal_cpu = 0;   // the same moment on the GPU's clock and as a QPC value
    std::atomic<bool> ready{false};
};
Pres g_pres;
std::mutex g_pres_latch_mutex;  // held by the latch thread while it reads presenter slots, and while they change
HANDLE g_pres_thread = nullptr;
HANDLE g_pres_wake = nullptr;
std::atomic<bool> g_pres_stop{false};
// Latched until a device change or an explicit switch away from own presentation.
// Only the game thread changes mode and takes over the shared Latewarp feature.
std::atomic<bool> g_rtss_fallback{false};
std::mutex g_pres_status_mutex;
char g_pres_status[256] = "not started";
std::atomic<bool> g_pres_shown{false};
std::atomic<uint64_t> g_pres_presented{0};
std::atomic<float> g_pres_fps{0.0f};
std::atomic<float> g_refresh_hz{0.0f};
std::atomic<float> g_pres_late{0.0f};  // share of presenter frames later than one target interval
std::atomic<float> g_pres_new_fps{0.0f};  // game frames the presenter moved on to per second
TurnStats g_own_turns, g_game_turns;  // protected by g_pres_status_mutex
char g_pres_queue[256] = "not created";  // the presenter queue's priority and NVIDIA hints (g_pres_status_mutex)
// The presenter's GPU work over the last second: from submission until the GPU starts it (median, 90th percentile)
// and how long it runs (median), in ms. The queue limit is a setting, not a measurement.
std::atomic<float> g_pres_gpu_wait{0.0f}, g_pres_gpu_wait_hi{0.0f}, g_pres_gpu_work{0.0f};
std::atomic<int> g_pres_queued{1};
// From a game frame's input (its Reflex marker) to the presenter first showing it, smoothed (QPC ticks).
std::atomic<int64_t> g_show_delay{0};
std::atomic<int64_t> g_cam_delay{0};    // the same from the frame's camera time (camera::Pose::t)
// The same for UE4 views, changing by at most 1 ms per picture: the presenter aims all of them from it (presenter_view).
std::atomic<int64_t> g_steady_delay{0};
std::atomic<int64_t> g_mouse_moved{0};  // when the mouse last moved (QPC, latch thread)
std::atomic<int> g_turn_source{0};  // see WarpStatus::turn_source
std::atomic<uint64_t> g_fg_mouse_late{0}, g_fg_mouse_changed{0}, g_fg_mouse_fallback{0}, g_fg_mouse_own{0};
std::atomic<int64_t> g_fg_in_game{0};    // the last warp in the game's frames with Frame Generation (QPC)

// When the own presentation captures the frame (present thread only).
struct CaptureSchedule {
    std::atomic<bool> sdr{false};  // current swap chain (read by the deferred ReShade callback and DLSS-G's evaluation)
    bool pending = false;     // the present event ran; reshade_present captures this frame
    bool in_present = false;  // reshade_present does not come: capture in the present event
    bool probe = false;       // captured in the present event; does reshade_present come again?
    int missed = 0, again = 0;
    uint64_t frame = 0;
    HWND hwnd = nullptr;
} g_capture;
bool g_overlay_mode = false;  // the mode of the last present

// A count can be verified for one camera and inferred from markers on the
// next. Keep per-picture scheduling intact, report the outcomes together.
struct FgWindow {
    FgStats current, last;
    int64_t start = 0, previous = 0;
    void record(int64_t now, const fg::Cadence& cadence, bool corrected, bool hud, bool bridge) {
        if (!previous || now - previous > qpc_freq() / 4) {
            current = {};
            last = {};
            start = now;
        }
        previous = now;
        ++current.pictures;
        current.corrected += corrected;
        current.hud += hud;
        current.bridged += bridge;
        if (cadence.have_index && !cadence.place) {
            ++current.groups;
            current.matched += cadence.reported;
        }
        if (now - start >= qpc_freq()) {
            last = current;
            current = {};
            start = now;
        }
    }
};

// Snapshot the marker once per present. The render thread can advance while ReShade runs.
// Generated pictures precede the rendered one (chasmlol's reflex2-framewarp-reshade, MIT).
struct FgState {
    bool on = false, by_index = false;
    bool exact = false;  // DLSS-G itself named this picture's game frame
    fg::PresentOrder order;
    uint64_t exact_pictures = 0, held = 0, marked = 0, raced = 0, early_depth = 0, early_hud = 0;
    int64_t started = 0;
    uint32_t index = 0;
    fg::Cadence cadence;
    FgWindow window;
    fg::Menu menu;
    CamParams prev, current;
    camera::FrameCam direct_camera;  // pinned for the remaining presents of this Reflex group
    bool prev_ok = false, current_ok = false;
    // When groups are presented (fg_earlier): the first present of the current one, the last present, and smoothed,
    // the time between the game's frames and between two presents of one group.
    struct Burst {
        int64_t first = 0, last = 0, frame = 0, gap = 0;
        uint32_t gaps = 0;
    } burst, group_timing;
    uint64_t made = 0, own = 0, unknown = 0, unmatched = 0, composed = 0, sizes[8] = {};
    uint64_t recovered = 0, untimed = 0, paired_depth = 0, protected_pictures = 0;
    uint64_t batches = 0, reported = 0;
    struct FrameDepth {  // pictures with the DLSS depth of their own game frame (depth_copy_for), and when it was
        uint64_t frames = 0;  // evaluated relative to that frame's Streamline camera
        uint64_t cached = 0, pending = 0, bridged = 0, unmatched = 0, legacy = 0, legacy_color = 0;
        float min_ms = 0.0f, max_ms = 0.0f;
    } depth;
    bool logged_depth = false, logged_warmup = false;
    struct TimingMisses {
        uint64_t cadence = 0, pose = 0, depth = 0, cut = 0, interval = 0;
    } misses;
    uint64_t masks = 0, differences = 0, rejected = 0, lost = 0;
    uint64_t draws = 0, rejected_draws = 0, unwarped = 0;
    uint64_t input_composed = 0, layer_paired = 0, layer_alpha = 0, near_splits = 0, near_held = 0, near_own = 0, near_scenery = 0;
    uint64_t near_moved = 0, near_travel = 0;  // masks moved to a generated picture; 1/16 px, over all held votes and own ones
    int near_score = 0;
    fg::Pace pace;
    struct Times {  // of pictures since the last report, in ticks
        uint64_t pictures = 0, late = 0, stamped = 0;
        int64_t ready = 0, work = 0, held = 0;
        double before = 0, warp = 0;  // GPU, ms: up to the warp, and from there on
    } times[2];  // generated, the game's own
    uint64_t projected_masks = 0, hud_comparisons = 0;
    bool logged_draw = false;
    // The HUD-less tag of a group's game frame, looked for at the group's first picture: found there, not tagged yet,
    // only newer frames tagged; found at a later picture of the group. Pictures that kept the HUD in place with an
    // earlier frame's mask, and pictures warped together with their HUD.
    uint64_t tag_first = 0, tag_not_yet = 0, tag_newer = 0, tag_late = 0, tag_copied = 0, reused = 0, bare = 0;
} g_fg;

// A group's game frame may lack its own tags (see pick_fg_tag): the HUD-less picture, HUD mask and depth of the
// frame before (or the one before that) stand in.
constexpr uint32_t kFgReuse = 2;
constexpr double kDifferenceLifetimeMs = 250.0;  // never carry a difference mask through a long pause
// The game may tag a frame a little after its Reflex present marker: the first pictures of a group may still take it.
constexpr uint32_t kFgLatePlaces = 2;

void bury(ComPtr<ID3D12Resource>&& r);

// One present of a Frame Generation group at `now` (`first`: the group's first).
void note_burst(FgState::Burst& b, bool first, int64_t now, bool rate_changed) {
    if (b.last && (now < b.last || now - b.last >= qpc_freq() / 5)) b = {};
    if (first) {
        const int64_t frame = now - b.first;
        if (frame >= qpc_freq() / 5) b = {};
        // A new multiplier changes the interval between generated pictures,
        // even when the underlying game runs at exactly the same rate.
        if (rate_changed) {
            b.gap = 0;
            b.gaps = 0;
        }
        if (b.first && frame > qpc_freq() / 500 && frame < qpc_freq() / 5)
            b.frame = b.frame ? b.frame + (frame - b.frame) / 8 : frame;
        b.first = now;
    } else if (b.last && now >= b.last && now - b.last < qpc_freq() / 10) {
        const int64_t gap = now - b.last;
        b.gap = b.gaps ? b.gap + (gap - b.gap) / 8 : gap;
        b.gaps = std::min(b.gaps + 1, 1000u);
    }
    b.last = now;
}

// How much earlier than its warp a picture aims (fg_view). The display shows a group's pictures evenly apart, the
// game's own last; DLSS-G may present them together (chasmlol's reflex2-framewarp-reshade, MIT, aims each picture
// as long before the group's last as it is shown before it). Presents already as far apart as the pictures are
// shown need nothing: each aims at its own warp.
int64_t fg_earlier(const fg::Cadence& cadence, const FgState::Burst& b) {
    if (!cadence.generated() || cadence.size < 2 || b.frame <= 0 || b.gaps < 4) return 0;
    const int64_t shown = b.frame / cadence.size;
    return int64_t(cadence.size - 1 - cadence.place) * std::max<int64_t>(0, shown - b.gap);
}

// The time from one picture's hand-over to the next while they come evenly (0: in bursts, or not known yet).
int64_t fg_gap(const fg::Cadence& cadence, const FgState::Burst& b) {
    if (cadence.size < 2 || b.frame <= 0 || b.gaps < 4) return 0;
    const int64_t even = b.frame / cadence.size;
    return b.gap >= even * 7 / 10 ? even : 0;
}

void write_view_trace();

void track_fg() {
    const int64_t last_fg = hooks::g_info.fg_qpc.load();
    const bool on = ms_since(last_fg) < 1000.0;
    if (on != g_fg.on) {
        if (!on) {
            write_view_trace();
            camera::clear_batches();
            // Retain fresh game tags that arrived during the NGX activity timeout.
            std::lock_guard<std::mutex> lock(g_tags_mutex);
            g_snapshot_depth_qpc = 0;
            for (auto* ring : {&g_tags_hudless, &g_tags_draw, &g_tags_depth, &g_tags_motion, &g_tags_ui, &g_tags_alpha})
                for (auto& e : ring->e) {
                    if (e.snapshot) bury(std::move(e.res));
                    if (e.snapshot || e.qpc <= last_fg || ms_since(e.qpc) > 100.0) e = {};
                }
        }
        const fg::Pace pace = g_fg.pace;  // the GPU takes as long as it did before a menu
        g_fg = {};
        g_fg.on = on;
        g_fg.pace = pace;
        g_fg_mouse_late = g_fg_mouse_changed = g_fg_mouse_fallback = g_fg_mouse_own = 0;
        if (on) g_fg.started = qpc_now();
        g_big_ui_until = g_hud_untrusted_until = 0;
        g_last_coverage = -1.0f;
        g_frame.color_ok = g_frame.depth_ok = g_frame.character_ok = g_frame.last_ui_ok = false;
        g_frame.scene_tag = g_frame.color_time = g_frame.fg_input_time = 0;
        g_frame.previous_ok = false;
        std::fill_n(g_hud_proven, 4, false);
        g_frame.depth_pivot = {};
        g_frame.relative_shot = 0;
        g_frame.protection = {};
        for (Slot& s : g_dev.slots) {
            s.stats_pending = false;
            s.probe_qpc = 0;
        }
        logf(Log::info, "frame generation: interpolation evaluations %s", on ? "active" : "stopped");
    }
    g_fg.by_index = hooks::present_frame(g_fg.index, on);
    uint32_t own = 0;
    const bool marked = hooks::async_present_frame(own);
    g_fg.exact = false;
    if (!on) return;
    if (g_fg.by_index) {
        const uint32_t newest = g_fg.index;
        const uint64_t evaluated = hooks::g_info.fg_frame.load();
        const uint32_t evaluated_index = uint32_t(evaluated);
        g_fg.index = g_fg.order.next(newest, marked, own, g_fg.cadence.size, evaluated ? &evaluated_index : nullptr);
        g_fg.exact = g_fg.order.exact;
        g_fg.marked += marked;
        g_fg.exact_pictures += g_fg.exact;
        g_fg.held += g_fg.order.held;
        g_fg.raced += g_fg.exact && newest != own;
    } else {
        g_fg.order = {};
    }
    auto& cadence = g_fg.cadence;
    // A missing or discontinuous marker breaks the identity of cached HUD data.
    // An indexed tag can still be picked up when the next marker arrives.
    if (!g_fg.by_index || !cadence.have_index || (g_fg.index != cadence.index && g_fg.index != cadence.index + 1)) {
        if (cadence.have_index) {
            std::lock_guard<std::mutex> lock(g_hud_mutex);
            for (auto& e : g_fg_hud)
                if (!g_fg.by_index || !e.matched || e.index != g_fg.index) e.time = 0;
        }
        g_fg.menu = {};
        g_fg.burst = g_fg.group_timing = {};
        g_big_ui_until = 0;
        g_frame.last_ui_ok = g_frame.previous_ok = g_frame.color_ok = false;
        g_frame.depth_ok = g_frame.character_ok = false;
    }
    if (!g_fg.by_index) {
        cadence = {};
        g_fg.prev_ok = g_fg.current_ok = false;
        g_fg.direct_camera = {};
        ++g_fg.lost;
    } else {
        const bool first = !cadence.have_index || g_fg.index != cadence.index;
        if (first) {
            g_fg.direct_camera = {};
            g_fg.prev_ok = g_fg.current_ok && cadence.have_index && g_fg.index == cadence.index + 1;
            if (g_fg.prev_ok) g_fg.prev = g_fg.current;
            g_fg.current_ok = false;
        }
        const int64_t now = qpc_now();
        const uint32_t previous_size = cadence.size;
        const uint32_t batch = first && g_settings.fg_support ? camera::batch_size(g_fg.index, now) : 0;
        const uint32_t count = cadence.next(g_fg.index, batch);
        note_burst(g_fg.burst, first, now, previous_size != cadence.size);
        if (first) {
            // Don't change the spacing partway through a burst as its gaps arrive.
            g_fg.group_timing = g_fg.burst;
            ++g_fg.batches;
            if (cadence.reported) ++g_fg.reported;
        }
        if (count) ++g_fg.sizes[std::min<uint32_t>(count, 7)];
        if (cadence.generated()) ++g_fg.made;
        else if (cadence.original()) ++g_fg.own;
        else ++g_fg.unknown;
    }
    static int64_t last_log = 0;
    if ((!g_fg.logged_warmup && ms_since(g_fg.started) > 1500.0) || ms_since(last_log) > 10000.0) {
        if (ms_since(g_fg.started) > 1500.0) g_fg.logged_warmup = true;
        last_log = qpc_now();
        logf(Log::info,
             "frame generation: groups 1/2/3/4/5/6/7+ = %llu/%llu/%llu/%llu/%llu/%llu/%llu, %s %ux; "
             "generated %llu, original %llu, unknown %llu, no marker %llu, missing previous camera %llu; "
             "HUD masks: native %llu, difference %llu, over limit %llu, composite passes %llu; "
             "HUD-less tag at a group's first picture: found %llu, not tagged yet %llu, only newer frames tagged %llu, "
             "found at a later picture %llu, matched temporary copies %llu; "
             "pictures with an earlier frame's HUD mask %llu, without HUD separation %llu",
             (unsigned long long)g_fg.sizes[1], (unsigned long long)g_fg.sizes[2], (unsigned long long)g_fg.sizes[3],
             (unsigned long long)g_fg.sizes[4], (unsigned long long)g_fg.sizes[5], (unsigned long long)g_fg.sizes[6],
             (unsigned long long)g_fg.sizes[7], cadence.reported ? "matched" : "estimate", cadence.size,
             g_fg.made, g_fg.own, g_fg.unknown, g_fg.lost, g_fg.unmatched,
             g_fg.masks, g_fg.differences, g_fg.rejected, g_fg.composed, g_fg.tag_first, g_fg.tag_not_yet, g_fg.tag_newer,
             g_fg.tag_late, g_fg.tag_copied, g_fg.reused, g_fg.bare);
        logf(Log::info, "FG pictures: recovered previous camera for %llu groups, %llu pictures without a safe correction, "
             "%llu with matched depth, %llu with character protection, %llu matched DLSS captures "
             "(evaluated %.1f to %.1f ms from its camera)", g_fg.recovered, g_fg.untimed,
             g_fg.paired_depth, g_fg.protected_pictures, g_fg.depth.frames, g_fg.depth.min_ms, g_fg.depth.max_ms);
        logf(Log::info, "FG depth: %llu cached pictures, %llu writes pending (%llu covered by adjacent depth and character mask), "
             "%llu without a matching copy, %llu busy ring skips, legacy tags paired by camera: %llu depth, %llu HUD-less",
             g_fg.depth.cached, g_fg.depth.pending, g_fg.depth.bridged, g_fg.depth.unmatched, g_depth_busy.exchange(0),
             g_fg.depth.legacy, g_fg.depth.legacy_color);
        g_fg.depth = {};
        logf(Log::info, "FG order: %llu pictures named by DLSS-G, %llu trusted (%llu while the game was already at the next frame), "
             "%llu kept in their frame by count; read on the GPU before the CPU saw them finished: depth %llu, HUD %llu",
             g_fg.marked, g_fg.exact_pictures, g_fg.raced, g_fg.held, g_fg.early_depth, g_fg.early_hud);
        g_fg.marked = g_fg.exact_pictures = g_fg.raced = g_fg.held = g_fg.early_depth = g_fg.early_hud = 0;
        const auto& m = g_fg.misses;
        fg::Cadence first = cadence;
        first.place = 0;
        logf(Log::info, "FG timing: %llu/%llu groups with a matched count, %llu/%llu indexed evaluations matched a camera; "
             "skipped pictures: cadence %llu, camera %llu, depth %llu, cut %llu, interval %llu; game frames %.1f ms apart, "
             "presents of a group %.2f ms apart: in the game's frames a %ux group's first picture aims %.1f ms before its warp",
             g_fg.reported, g_fg.batches, hooks::g_info.fg_matches.exchange(0), hooks::g_info.fg_reports.exchange(0),
             m.cadence, m.pose, m.depth, m.cut, m.interval, qpc_ms(g_fg.burst.frame), qpc_ms(g_fg.burst.gap), cadence.size,
             qpc_ms(fg_earlier(first, g_fg.group_timing)));
        g_fg.batches = g_fg.reported = 0;
        g_fg.misses = {};
        logf(Log::info, "FG mouse: %llu updates at GPU arrival (%llu changed angle), %llu kept at submission, "
             "%llu own presentation refreshes", g_fg_mouse_late.exchange(0), g_fg_mouse_changed.exchange(0),
             g_fg_mouse_fallback.exchange(0), g_fg_mouse_own.exchange(0));
        logf(Log::info, "FG HUD: %llu masks from pre-interpolation draws (%llu over limit), %llu estimated originals, "
             "%llu own presentation pictures held unwarped for missing HUD data",
             g_fg.draws, g_fg.rejected_draws, g_fg.differences - g_fg.draws, g_fg.unwarped);
        g_fg.draws = g_fg.rejected_draws = g_fg.unwarped = 0;
        logf(Log::info, "FG UI inputs: %llu/%llu pairs available, %llu pairs recorded, %llu pictures composed, %llu busy, %llu incompatible, "
                        "SDR layers: %llu paired with backbuffer, %llu alpha only",
             hooks::g_info.fg_hud_pairs.exchange(0), hooks::g_info.fg_hud_checks.exchange(0),
             g_fg_hud_copies.exchange(0), g_fg.input_composed, g_fg_hud_busy.exchange(0), g_fg_hud_rejected.exchange(0),
             g_fg.layer_paired, g_fg.layer_alpha);
        g_fg.input_composed = g_fg.layer_paired = g_fg.layer_alpha = 0;
        logf(Log::info, "FG layers: %llu projected character masks, %llu Streamline HUD position comparisons, "
             "%llu HUD frames searched for signs in the world, %llu frames searched for near scenery (proof %d, votes %llu held, %llu moving by themselves, %llu scenery)",
             g_fg.projected_masks, g_fg.hud_comparisons, g_fg_hud_tracked.exchange(0), g_fg.near_splits, g_fg.near_score, g_fg.near_held,
             g_fg.near_own, g_fg.near_scenery);
        const auto each = [](const FgState::Times& t, int64_t ticks) { return t.pictures ? qpc_ms(ticks) / double(t.pictures) : 0.0; };
        const auto gpu = [](const FgState::Times& t, double ms) { return t.stamped ? ms / double(t.stamped) : 0.0; };
        const auto &made = g_fg.times[0], &own = g_fg.times[1];
        logf(Log::info, "FG screen, generated/rendered pictures: GPU free %.2f/%.2f ms after the hand-over, done %.2f/%.2f ms after the mouse "
             "read, of that GPU work %.2f/%.2f ms before the warp and %.2f/%.2f ms from there on; mouse read %.2f ms and shown %.2f ms after "
             "the hand-over (0: as soon as possible), waited %.2f/%.2f ms, too late %llu/%llu of %llu/%llu",
             each(made, made.ready), each(own, own.ready), each(made, made.work), each(own, own.work), gpu(made, made.before),
             gpu(own, own.before), gpu(made, made.warp), gpu(own, own.warp), qpc_ms(g_fg.pace.read), qpc_ms(g_fg.pace.show),
             each(made, made.held), each(own, own.held), made.late, own.late, made.pictures, own.pictures);
        logf(Log::info, "FG near: what is held (weapon, hands) moved %.1f px per game frame, %llu masks moved to where a generated picture shows it",
             double(g_fg.near_travel) / 16 / double(std::max<uint64_t>(1, g_fg.near_held + g_fg.near_own)), g_fg.near_moved);
        g_fg.times[0] = g_fg.times[1] = {};
        g_fg.projected_masks = g_fg.hud_comparisons = g_fg.near_splits = g_fg.near_held = g_fg.near_own = g_fg.near_scenery = 0;
        g_fg.near_moved = g_fg.near_travel = 0;
        g_fg.recovered = g_fg.untimed = g_fg.paired_depth = g_fg.protected_pictures = 0;
        std::memset(g_fg.sizes, 0, sizeof(g_fg.sizes));
        g_fg.made = g_fg.own = g_fg.unknown = g_fg.lost = g_fg.unmatched = g_fg.composed = 0;
        g_fg.masks = g_fg.differences = g_fg.rejected = 0;
        g_fg.tag_first = g_fg.tag_not_yet = g_fg.tag_newer = g_fg.tag_late = g_fg.tag_copied = g_fg.reused = g_fg.bare = 0;
    }
}

void set_pres_status(const char* fmt, ...) {
    char text[256];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    std::lock_guard<std::mutex> lock(g_pres_status_mutex);
    std::memcpy(g_pres_status, text, sizeof(text));
}

void bury(ComPtr<ID3D12Resource>&& r) {
    if (!r) return;
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.emplace_back(g_presents.load() + 16, std::move(r));
}

void dig(uint64_t now) {
    std::lock_guard<std::mutex> lock(g_grave_mutex);
    g_grave.erase(std::remove_if(g_grave.begin(), g_grave.end(), [now](const auto& e) { return e.first <= now; }), g_grave.end());
}

D3D12_CPU_DESCRIPTOR_HANDLE cpu_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.cpu0;
    c.ptr += SIZE_T(i) * g_dev.inc;
    return c;
}
D3D12_GPU_DESCRIPTOR_HANDLE gpu_at(UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE g = g_dev.gpu0;
    g.ptr += UINT64(i) * g_dev.inc;
    return g;
}
D3D12_CPU_DESCRIPTOR_HANDLE rtv_at(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE c = g_dev.rtv0;
    c.ptr += SIZE_T(i) * g_dev.rtv_inc;
    return c;
}

void write_srv(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    g_dev.dev->CreateShaderResourceView(r, &d, cpu_at(at));
}
void write_uav(UINT at, ID3D12Resource* r, DXGI_FORMAT f) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = f;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}
void write_uav_raw(UINT at, ID3D12Resource* r, UINT bytes) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    d.Buffer.NumElements = bytes / 4;
    d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    g_dev.dev->CreateUnorderedAccessView(r, nullptr, &d, cpu_at(at));
}

void write_srv_raw(UINT at, ID3D12Resource* r, UINT bytes) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = DXGI_FORMAT_R32_TYPELESS;
    d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Buffer.NumElements = bytes / 4;
    d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    g_dev.dev->CreateShaderResourceView(r, &d, cpu_at(at));
}

ComPtr<ID3D12Resource> make_texture(uint32_t w, uint32_t h, DXGI_FORMAT f, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                    const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = f;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a %ux%u texture (format %d): 0x%08X", w, h, int(f), unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

ComPtr<ID3D12Resource> make_buffer(UINT64 size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state,
                                   const wchar_t* name) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = heap;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    d.Flags = flags;
    ComPtr<ID3D12Resource> r;
    const HRESULT hr = g_dev.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&r));
    if (FAILED(hr)) {
        logf(Log::error, "could not create a buffer: 0x%08X", unsigned(hr));
        return nullptr;
    }
    r->SetName(name);
    return r;
}

// Creates a command list through the NGX device and finds the native list behind it (ReShade reports
// it in init_command_list, see Warp::on_init_command_list).
HRESULT make_list(ID3D12CommandAllocator* allocator, ComPtr<ID3D12GraphicsCommandList>& list, ID3D12CommandList*& exec) {
    t_want_native_list = true;
    t_native_list = nullptr;
    HRESULT hr = g_dev.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr, IID_PPV_ARGS(&list));
    t_want_native_list = false;
    if (FAILED(hr)) return hr;
    if (g_dev.proxy) {
        if (!t_native_list) return E_NOINTERFACE;
        exec = t_native_list;
    } else {
        exec = list.Get();
    }
    list->Close();
    return S_OK;
}

// An earlier timed-out request can still signal this event. Only the fence
// value proves the slot is reusable. UINT64_MAX means the device was removed.
bool wait_fence(ID3D12Fence* fence, HANDLE event, uint64_t value, DWORD ms) {
    if (!fence) return !value;
    uint64_t done = fence->GetCompletedValue();
    if (done < value) {
        if (!event || FAILED(fence->SetEventOnCompletion(value, event))) return false;
        const auto start = qpc_now();
        DWORD left = ms;
        do {
            const auto wake = WaitForSingleObject(event, left);
            done = fence->GetCompletedValue();
            if (wake != WAIT_OBJECT_0 || done >= value) break;
            const auto elapsed = qpc_ms(qpc_now() - start);
            if (elapsed >= ms) break;
            left = ms - DWORD(elapsed);
        } while (left);
    }
    return done != UINT64_MAX && done >= value;
}
void release_stale_fg_gates(int64_t now);
bool wait_idle() {
    if (wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 100)) return true;
    if (!g_dev.fence || g_dev.fence->GetCompletedValue() == UINT64_MAX) return false;
    release_stale_fg_gates(qpc_now());
    return wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 1900);
}
bool wait_pres_idle() { return wait_fence(g_pres.fence.Get(), g_pres.fence_event, g_pres.fence_next, 2000); }

// No changes to the game's debug settings. If the runtime already collected
// breadcrumbs, record a bounded list of unfinished work once per device.
void report_device_loss() {
    if (g_dev.removed.exchange(true)) return;
    ComPtr<ID3D12Device> dev = g_dev.native;
    if (!dev) return;
    logf(Log::error, "GPU device removed at present %llu, reason 0x%08X, busy depth slots skipped %llu",
         g_presents.load(), unsigned(dev->GetDeviceRemovedReason()), g_depth_busy.load());
    ComPtr<ID3D12DeviceRemovedExtendedData> dred;
    D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT data{};
    if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dred))) || FAILED(dred->GetAutoBreadcrumbsOutput(&data)) ||
        !data.pHeadAutoBreadcrumbNode) {
        logf(Log::warning, "DRED breadcrumbs unavailable");
        return;
    }
    unsigned seen = 0, logged = 0;
    for (auto* n = data.pHeadAutoBreadcrumbNode; n && seen < 256 && logged < 12; n = n->pNext, ++seen) {
        if (!n->pLastBreadcrumbValue) continue;
        const UINT done = *n->pLastBreadcrumbValue;
        if (done >= n->BreadcrumbCount) continue;
        logf(Log::warning, "DRED unfinished list %p (%.80ls), queue %p, progress %u/%u",
             n->pCommandList, n->pCommandListDebugNameW ? n->pCommandListDebugNameW : L"unnamed",
             n->pCommandQueue, done, n->BreadcrumbCount);
        ++logged;
    }
}

// FG can move presents to another queue. A larger value signalled there could
// overtake all our outstanding work. Never make game queues wait on each other.
bool present_queue_ready(ID3D12CommandQueue* queue, WarpStatus& st) {
    const auto done = g_dev.fence->GetCompletedValue();
    if (!queue || g_dev.fence_failed || done == UINT64_MAX || g_dev.removed.load()) {
        std::snprintf(st.state, sizeof(st.state), "present queue unavailable (see ReShade.log)");
        return false;
    }
    if (g_dev.fence_queue && g_dev.fence_queue != queue && done < g_dev.fence_next) {
        std::snprintf(st.state, sizeof(st.state), "waiting for the previous present queue");
        return false;
    }
    return true;
}

bool signal_present(ID3D12CommandQueue* queue, WarpStatus& st) {
    g_dev.fence_queue = queue;
    const HRESULT hr = queue->Signal(g_dev.fence.Get(), ++g_dev.fence_next);
    if (SUCCEEDED(hr)) return true;
    g_dev.fence_failed = true;
    std::snprintf(st.state, sizeof(st.state), "present fence signal failed (0x%08X)", unsigned(hr));
    logf(Log::error, "%s, device status 0x%08X", st.state, unsigned(g_dev.native->GetDeviceRemovedReason()));
    return false;
}

// ----------------------------------------------------------------------------------------------------
// Late-latch thread. FG uses a single update before the GPU reads the matrix.
// ----------------------------------------------------------------------------------------------------

HANDLE g_latch_thread = nullptr;
HANDLE g_latch_wake = nullptr;
std::atomic<bool> g_latch_stop{false};

// Fallback for mouse-only pictures with no matched camera and input sample.
int64_t aim_delay() {
    const double keep = 1.0 - std::clamp(double(g_settings.latency_reduction), 0.0, 1.0);
    return int64_t(double(g_show_delay.load()) * keep);
}

// From chasmlol/reflex2-framewarp-reshade (MIT), framewarp.cpp:4873-4879,6335-6341.
struct AheadStats {
    int64_t start = 0;
    int frames = 0, led = 0, moving = 0, paused[9]{};
    double x = 0, y = 0, peak_x = 0, peak_y = 0;
    double off = 0, past = 0, peak_past = 0;
    int pictures = 0, full_x = 0, full_y = 0;  // generated ones too; the correction was as large as it may be
    double warp_x = 0, warp_y = 0;
};
std::mutex g_ahead_mutex;
AheadStats g_ahead_stats;

void reset_ahead() {
    std::lock_guard<std::mutex> lock(g_ahead_mutex);
    g_ahead_stats = {};
    g_ahead.reach = g_ahead.lag = g_ahead.able = g_ahead.settles = 0;
}

// ViewTrace: what each picture showed, to tell an uneven game camera from an uneven correction. Keeps the newest
// half minute and writes it when frame generation stops (a menu), never during play.
struct ViewTrace {
    struct Row {
        int64_t at = 0, ref = 0, x = 0, ref_x = 0, lead_x = 0;
        uint32_t index = 0, place = 0;
        float unit = 0, warp = 0, warp_pitch = 0;
        double camera = 0;
        bool generated = false, warped = false, posed = false;
        int64_t y = 0, ref_y = 0, lead_y = 0;
        float up = 0, unit_y = 0;  // the camera's angle above the horizon; per vertical count
        float eye[3] = {};         // the correction's move, in metres
    };
    static constexpr size_t kRows = 4000;
    std::mutex mutex;
    std::vector<Row> rows;
    size_t next = 0;
    camera::Pose last;
    double heading = 0;

    void add(const CamParams& c, const View& v, int64_t at, bool warped) {
        if (!g_settings.view_trace || !c.grouped) return;
        int64_t x, y;
        g_input.read(x, y);
        std::lock_guard<std::mutex> lock(mutex);
        if (c.base.ok) {
            float yaw = 0, pitch = 0;
            if (last.ok) camera::turn_between(last, c.base, yaw, pitch);
            heading += yaw;
            last = c.base;
        }
        const Row row{at, c.ref_qpc, x, c.ref_x, c.ref_lead_x, c.picture_index, c.picture_place, c.yaw_per_count,
                      v.yaw, v.pitch, heading, c.generated, warped, c.base.ok, y, c.ref_y, c.ref_lead_y, c.pitch0, c.pitch_per_count,
                      {v.eye[0], v.eye[1], v.eye[2]}};
        if (rows.size() < kRows) rows.push_back(row);
        else rows[next] = row;
        next = (next + 1) % kRows;
    }

    void write() {
        std::lock_guard<std::mutex> lock(mutex);
        if (rows.size() < 500) return;
        std::string text = "ms,frame,place,generated,warped,posed,camera_deg,warp_deg,warp_pitch_deg,mouse,ref_mouse,lead,ref_age_ms,deg_per_count,"
                           "qpc_ms,camera_up_deg,mouse_y,ref_mouse_y,lead_y,deg_per_count_y,warp_right,warp_up,warp_ahead\n";
        const size_t first = rows.size() < kRows ? 0 : next;
        constexpr double deg = 57.295779513;
        for (size_t i = 0; i < rows.size(); ++i) {
            const Row& r = rows[(first + i) % rows.size()];
            char line[384];
            std::snprintf(line, sizeof(line), "%.3f,%u,%u,%d,%d,%d,%.4f,%.4f,%.4f,%lld,%lld,%lld,%.3f,%.6f,%.3f,%.4f,%lld,%lld,%lld,%.6f,%.4f,%.4f,%.4f\n",
                          qpc_ms(r.at - rows[first].at), r.index, r.place, r.generated, r.warped, r.posed, r.camera * deg,
                          r.warp * deg, r.warp_pitch * deg, r.x, r.ref_x, r.lead_x, r.ref ? qpc_ms(r.at - r.ref) : 0.0, r.unit * deg,
                          qpc_ms(r.at), r.up * deg, r.y, r.ref_y, r.lead_y, r.unit_y * deg, r.eye[0], r.eye[1], r.eye[2]);
            text += line;
        }
        static int files = 0;
        const std::wstring path = module_folder(self_module()) + L"Reflex2Warp_views" + std::to_wstring(files++ % 4) + L".csv";
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(f, text.data(), DWORD(text.size()), &written, nullptr);
            CloseHandle(f);
            logf(Log::info, "view trace: %zu pictures written", rows.size());
        }
        rows.clear();
        next = 0;
        last = {};
    }
} g_view_trace;

void write_view_trace() { g_view_trace.write(); }

void ahead_frame(const CamParams& c, const View& v, int64_t at, int64_t lag) {
    if (!at) return;
    g_view_trace.add(c, v, at, true);
    std::lock_guard<std::mutex> lock(g_ahead_mutex);
    auto& a = g_ahead;
    {
        auto& s = g_ahead_stats;
        ++s.pictures;
        s.warp_x += std::fabs(v.yaw);
        s.warp_y += std::fabs(v.pitch);
        s.full_x += std::fabs(v.yaw) > 0.98f * a.undo_yaw && a.undo_yaw > 0;
        s.full_y += std::fabs(v.pitch) > 0.98f * a.undo_pitch && a.undo_pitch > 0;
    }
    if (c.generated) return;
    const auto smooth = [](std::atomic<int64_t>& value, int64_t sample) {
        if (sample <= 0 || sample >= qpc_freq() / 5) return;
        const auto before = value.load();
        value = before ? before + std::llround(double(sample - before) * 0.05) : sample;
    };
    if (c.ref_qpc) smooth(a.reach, at - c.ref_qpc);
    if (!lag) a.lag = 0;  // live aim has no delay, even after a settings change
    else smooth(a.lag, lag);
    auto& s = g_ahead_stats;
    if (!s.start) s.start = at;
    ++s.frames;
    ++s.paused[a.pause(at)];
    constexpr double deg = 57.295779513;
    const double x = double(c.ref_lead_x) * c.yaw_per_count, y = double(c.ref_lead_y) * c.pitch_per_count;
    if (c.ref_lead_x || c.ref_lead_y) {
        ++s.led;
        s.x += std::abs(x);
        s.y += std::abs(y);
        s.peak_x = std::max(s.peak_x, std::abs(x));
        s.peak_y = std::max(s.peak_y, std::abs(y));
    }
    // A view past everywhere the mouse has been since the picture's input will spring back.
    int64_t low, high, newest;
    if (c.ref_qpc && c.yaw_per_count && camera::mouse_range(c.ref_qpc, at, low, high, newest) && low < high) {
        const double view = double(c.ref_x) + double(v.yaw) / c.yaw_per_count, scale = std::abs(double(c.yaw_per_count));
        const double past = std::max({0.0, view - double(high), double(low) - view}) * scale;
        ++s.moving;
        s.off += std::abs(view - double(newest)) * scale;
        s.past += past;
        s.peak_past = std::max(s.peak_past, past);
    }
    if (at - s.start < 3 * qpc_freq()) return;
    const double mean = deg / std::max(1, s.led), each = deg / std::max(1, s.moving);
    char vertical[80]{};
    if (a.vertical) std::snprintf(vertical, sizeof(vertical), ", pitch %.3f/%.3f", s.y * mean, s.peak_y * deg);
    const auto& p = s.paused;
    logf(Log::info, "Draw ahead %.2f: reach %.2f ms, aim lag %.2f ms, ahead %.2f ms, %d/%d game frames led, "
         "mean/max yaw %.3f/%.3f%s deg, %d turning: view off the mouse by %.3f deg, past its path by %.3f/%.3f deg, settles %lld, "
         "paused off %d input %d calibration %d idle %d camera %d sensitivity %d reach %d latency %d",
         double(a.share), qpc_ms(a.reach), qpc_ms(a.lag), qpc_ms(int64_t(a.ahead())), s.led, s.frames,
         s.x * mean, s.peak_x * deg, vertical, s.moving, s.off * each, s.past * each, s.peak_past * deg, a.settles.exchange(0),
         p[1], p[2], p[3], p[4], p[5], p[6], p[7], p[8]);
    const double share = 1.0 / std::max(1, s.pictures);
    logf(Log::info, "Turns: the warp added %.2f deg sideways and %.2f up or down per picture, as much as it may (%.2f/%.2f) in %.0f%% and %.0f%% of "
         "%d pictures; the camera looks %.1f deg up", s.warp_x * deg * share, s.warp_y * deg * share, a.undo_yaw * deg, a.undo_pitch * deg,
         100 * s.full_x * share, 100 * s.full_y * share, s.pictures, c.pitch0 * deg);
    s = {};
    s.start = at;
}

void finish_ahead(Slot& s) {
    if (s.ahead_time) ahead_frame(s.cam, s.ahead_view, s.ahead_time, s.ahead_lag);
    s.ahead_time = 0;
}

// The presenter shows a newly captured frame for the first time, in its frame meant to be seen at `at` (QPC).
void note_shown(const CamParams& c, int64_t at, bool new_timeline = false) {
    if (new_timeline) reset_ahead();
    if (new_timeline) g_cam_delay = g_show_delay = g_steady_delay = 0;
    // Limit changes to the shared sampling timeline to 1 ms per picture.
    const auto smooth = [at](std::atomic<int64_t>& delay, int64_t since, bool steady) {
        if (!since) return;
        const int64_t d = at - since;
        if (d <= 0 || d > qpc_freq() / 4) return;  // over 250 ms: a hitch, not the usual delay
        const int64_t old = delay.load();
        const int64_t step = (d - old) / 8, ms = qpc_freq() / 1000;
        delay = old > 0 ? old + (steady ? std::clamp(step, -ms, ms) : step) : d;
    };
    smooth(g_show_delay, c.ref_qpc, true);
    if (c.base.ok) smooth(g_cam_delay, c.base.t, false);
    if (c.base.ok && c.direct && c.ue4) smooth(g_steady_delay, c.base.t, true);
}

// The mouse is in use: it moved within the last 150 ms (or two frame delays, the longer).
bool mouse_in_use(int64_t now) {
    const int64_t moved = g_mouse_moved.load();
    return moved && now - moved < std::max(qpc_freq() * 150 / 1000, 2 * g_show_delay.load());
}

bool first_person();

// Views between the game's pictures follow the camera's position too: a first-person camera's, and a third-person
// one's only when asked. A third-person camera follows its character, which a warp for the camera's movement treats
// as scenery: the character would slide back between pictures and jump forward with each new one. Without it the
// view turns around the character (the estimated pivot), which stays where the picture has it.
bool movement_warped() { return g_settings.warp_movement && (g_settings.warp_movement_third_person || first_person()); }

View limit_game_view(const CamParams& c, View v, bool fg, float phase = 1.0f, bool smooth_pan = false);

// A direct evaluation is timestamped at rendering, not at input sampling. Its mouse tail
// can be empty, or contain the start of a different turn. Use only the part that agrees
// with the observed direction, and only to refine the extrapolated part of the turn.
float direct_tail_gain(const camera::Motion& m, float yaw, float pitch) {
    const float x = m.predicted_yaw, y = m.predicted_pitch;
    const float speed2 = x * x + y * y, dot = x * yaw + y * pitch;
    if (!(speed2 > 1e-10f && dot > 0 && dot * dot >= 0.75f * speed2 * (yaw * yaw + pitch * pitch))) return 0;
    const float ratio = dot / speed2;
    if (!(ratio > 0.25f && ratio < 2.0f)) return 0;
    return (ratio - 1.0f) * 0.125f;
}

// Both presentation modes use the game's camera for controller turns and movement.
bool camera_view_at(CamParams& c, int64_t aim, int64_t now, bool mouse, bool move, View& v, bool in_game = false,
                    float* phase = nullptr, int64_t live_x = 0, int64_t live_y = 0, bool* smooth_pan = nullptr,
                    bool before_picture = false, bool mouse_stopped = false) {
    camera::Motion m;
    camera::MotionOptions options;
    options.in_game = in_game || mouse_stopped;
    if (mouse_stopped) options.check_through = now;
    options.grouped = c.grouped;
    options.before_picture = before_picture;
    const bool separate_orbit = c.direct || c.grouped || mouse_stopped || c.base.pivot.distance > 0;
    options.orbit = separate_orbit ? c.orbit : 0.0f;
    options.fit_local = c.direct && c.depth && c.orbit == 0 && pivot_mode(g_settings) == 0;
    options.depth_pivot = c.depth_pivot;
    options.smooth_picture = phase && c.character_mask;
    options.smooth_travel = c.ue4 && move && c.depth && !c.grouped && c.orbit >= kThirdPersonPivot;
    if (!camera::motion_at(aim, c.base, c.direct || (!mouse && !mouse_stopped), m, options)) return false;
    if (m.local_orbit > 0) c.orbit = m.local_orbit;
    if (phase) *phase = m.phase;
    if (smooth_pan) *smooth_pan = m.sampled || m.steady;
    v.valid = true;
    v.sampled = m.sampled;
    v.yaw = m.yaw;
    v.pitch = m.pitch;
    // If translation didn't fit the observed turn, adding its residual back
    // can cancel the depth-derived orbit. Keep straight travel and fade it out on turns.
    if (move) {
        v.travel_phase = m.travel_phase;
        const float travel = c.depth_pivot && m.phase > 0
            ? std::clamp(1.0f - std::hypot(v.yaw, v.pitch) * 160.0f / m.phase, 0.0f, 1.0f) : 1.0f;
        for (int i = 0; i < 3; ++i) v.eye[i] = m.move[i] * travel;
    }
    if (!move || separate_orbit) add_orbit(c, 0.0f, 0.0f, v.yaw, v.pitch, v.eye);
    int source = 2;
    int64_t x0, y0, x1, y1;
    if (mouse && aim > m.known && camera::game_mouse_at(m.known, x0, y0)) {
        if (aim >= now || !camera::mouse_at(aim, x1, y1)) {
            if (in_game) {
                x1 = live_x;
                y1 = live_y;
            } else g_input.read(x1, y1);
        }
        float dx = float(x1 - x0) * c.yaw_per_count, dy = float(y1 - y0) * c.pitch_per_count;
        if (c.direct) {
            const float gain = direct_tail_gain(m, dx, dy);
            dx = m.predicted_yaw * gain;
            dy = m.predicted_pitch * gain;
        }
        const float yaw1 = v.yaw + dx;
        const float pitch1 = v.pitch + dy;
        add_orbit(c, v.yaw, v.pitch, yaw1, pitch1, v.eye);
        v.yaw = yaw1;
        v.pitch = pitch1;
        if (dx != 0 || dy != 0) source = 3;
    }
    g_turn_source.store(source, std::memory_order_relaxed);
    return true;
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y);

// A picture without camera matrices has one estimate of the background's turn (from DLSS motion), read once.
struct GroupRefresh {
    View end;
    bool sampled = false;
};

// DLSS reports where each current pixel was in the previous picture. Estimate
// the common background turn, in radians per rendered frame. Nearby objects,
// unrendered sky, large cuts and competing directions cannot steer the view.
View background_turn(const CamParams& c, const FlowSample* grid, bool inverted) {
    if (!grid || !c.relative_depth || !(c.vfov > 0.05f && c.vfov < 3 && c.aspect > 0)) return {};
    constexpr int count = kFlowCols * kFlowRows;
    struct Sample { float x, y, z; UINT column; };
    Sample turns[count];
    float dist[count], yaw[count], pitch[count];
    const float ty = std::tan(c.vfov * 0.5f), tx = ty * c.aspect;
    int n = 0;
    for (UINT j = 0; j < kFlowRows; ++j) for (UINT i = 0; i < kFlowCols; ++i) {
        const auto& s = grid[j * kFlowCols + i];
        const float d = inverted ? s.depth : 1 - s.depth;
        if (!(d > 1e-7f && d < 1.0f && std::fabs(s.u) < 0.24f && std::fabs(s.v) < 0.24f)) continue;
        const float x = ((2 * i + 1.0f) / kFlowCols - 1) * tx;
        const float y = (1 - (2 * j + 1.0f) / kFlowRows) * ty;
        const float dx = 2 * s.u * tx, dy = -2 * s.v * ty;
        // First-order pinhole projection. A third-person orbit cancels the
        // rotation near the character. Discard those ill-conditioned samples.
        const float a = 1.0f - c.orbit * d / 0.1f;
        if (a < 0.40f) continue;
        const float det = a * (a + x * x + y * y);
        const float u = ((a + y * y) * dx - x * y * dy) / det;
        const float v = ((a + x * x) * dy - x * y * dx) / det;
        if (!(std::fabs(u) < 0.18f && std::fabs(v) < 0.18f)) continue;
        dist[n] = d;
        turns[n++] = {u, v, d, i};
    }
    if (n < 24) return {};
    const auto quantile = [](float* v, int size, int k) {
        std::nth_element(v, v + k, v + size);
        return v[k];
    };
    const float far_limit = quantile(dist, n, n * 3 / 5);
    int m = 0;
    for (int i = 0; i < n; ++i) if (turns[i].z <= far_limit) {
        yaw[m] = turns[i].x;
        pitch[m++] = turns[i].y;
    }
    const float u = quantile(yaw, m, m / 2), v = quantile(pitch, m, m / 2);
    const float length = std::hypot(u, v);
    if (length > 0.14f) return {};
    const float tolerance = std::max(0.0012f, 0.28f * length);
    int agree = 0, left = 0, right = 0;
    for (int i = 0; i < n; ++i) if (turns[i].z <= far_limit) {
        const float x = turns[i].x - u, y = turns[i].y - v;
        if (x * x + y * y <= tolerance * tolerance) {
            ++agree;
            left += turns[i].column < kFlowCols * 3 / 8;
            right += turns[i].column >= kFlowCols * 5 / 8;
        }
    }
    if (agree * 5 < m * 3 || left < 3 || right < 3) return {};
    if (length < 0.00012f) return View{0, 0, {}, true, true};
    return View{u, v, {}, true, true};
}

// A captured picture has one motion estimate. Repeats advance smoothly from
// the unmodified picture, without applying the same delta once per submission.
View relative_view(const CamParams& c, int64_t at, const View& turn) {
    if (!c.first_shown || c.picture_period <= 0) return View{0, 0, {}, true, true};
    const float phase = std::clamp(float(at - c.first_shown) / float(c.picture_period), 0.0f, 1.0f);
    const float reach = std::clamp(g_settings.latency_reduction, 0.0f, 1.0f);
    const bool estimate = g_settings.follow_game_camera && turn.valid && reach < 1.0f;
    View v{0, 0, {}, true, estimate && reach == 0.0f};
    if (estimate) {
        v.yaw = turn.yaw * phase;
        v.pitch = turn.pitch * phase;
    }
    if (!estimate || reach > 0) {
        int64_t x = c.ref_x, y = c.ref_y;
        bool covered = false;
        const int64_t sample = c.ref_qpc + int64_t(double(phase) * c.picture_period);
        if (!estimate && reach < 1 && c.ref_qpc && camera::mouse_at(sample, x, y, &covered)) {
            // A sample just beyond the input history returns its newest value.
            // Don't jump to zero on the last repeat of a slow picture.
            v.yaw = float(x - c.ref_x) * c.yaw_per_count;
            v.pitch = float(y - c.ref_y) * c.pitch_per_count;
            v.sampled = covered && reach == 0.0f;
        }
        if (reach > 0 && c.ref_qpc) {
            g_input.read(x, y);
            const View live = mouse_view(c, x, y);
            v.yaw += (live.yaw - v.yaw) * reach;
            v.pitch += (live.pitch - v.pitch) * reach;
        }
    }
    g_turn_source.store(estimate ? 4 : 1, std::memory_order_relaxed);
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return limit_game_view(c, v, false, phase + (1 - phase) * reach, estimate);
}

// The helper timestamps even a single count. A return to the starting
// position is a real sample too. Once a later picture has consumed that
// report, let controller motion through without waiting for a timeout.
bool paired_mouse(const CamParams& c) {
    return !c.direct && c.paired_input && c.ref_qpc > 0 && c.ref_qpc == c.base.t;
}

enum class MouseTiming { inactive, live, stopped };

MouseTiming mouse_timing(const CamParams& c, int64_t report, int64_t moved) {
    const int64_t stamp = report ? report : moved;
    if (!stamp) return MouseTiming::inactive;
    if (stamp >= c.ref_qpc) return MouseTiming::live;
    // Only the first picture to consume the last count can carry the old
    // turn velocity. Check adjacent input times, not a controller timeout.
    if (!c.base.has_index || c.ref_qpc - stamp > camera::sample_gap_limit(false)) return MouseTiming::inactive;
    camera::FrameCam prev;
    if (camera::find(true, c.base.index - 1, prev) == 2 && !prev.ngx && prev.orientation_ok &&
        prev.input_qpc > 0 && prev.input_qpc <= stamp && c.ref_qpc - prev.input_qpc <= camera::sample_gap_limit(false))
        return MouseTiming::stopped;
    return MouseTiming::inactive;
}

// Use one mouse timeline across picture changes. The picture supplies the
// origin of the correction, never an additional turn from camera history.
View presenter_mouse_view(int64_t at, const CamParams& c, bool move, float reach, int64_t x, int64_t y) {
    if (!paired_mouse(c) || at <= c.base.t || at - c.base.t > qpc_freq() / 4 ||
        c.missing_subject_depth || !(c.max_angle > 0.0f)) return {};
    const int64_t delay = reach >= 0.99f ? 0 : int64_t(double(g_show_delay.load()) * (1.0 - double(reach)));
    int64_t sample_t = std::max(c.ref_qpc, at - delay);
    int64_t sx, sy;
    bool covered = false;
    if (sample_t < at && camera::mouse_at(sample_t, sx, sy, &covered) && covered) {
        x = sx;
        y = sy;
    } else {
        sample_t = at;
    }

    camera::Motion m;
    camera::MotionOptions options;
    options.in_game = true;  // reject cuts and gaps, even while holding an old picture
    options.check_through = at;
    options.orbit = c.orbit;
    options.depth_pivot = c.depth_pivot;
    if (!camera::motion_at(sample_t, c.base, true, m, options)) return {};

    const auto turn = [&](int64_t target, int64_t origin, float gain) {
        const float raw = float(double(target) - double(origin)) * gain;
        return std::isfinite(raw) ? std::clamp(raw, -c.max_angle, c.max_angle) : 0.0f;
    };
    View v;
    v.yaw = turn(x, c.ref_x, c.yaw_per_count);
    v.pitch = turn(y, c.ref_y, c.pitch_per_count);
    const bool third = c.orbit >= kThirdPersonPivot;
    if (move && (!third || g_settings.warp_movement_third_person)) {
        float travel = c.depth_pivot && m.phase > 0
            ? std::clamp(1.0f - std::hypot(m.yaw, m.pitch) * 160.0f / m.phase, 0.0f, 1.0f) : 1.0f;
        if (third) {
            // A small error in the arm looks like sideways travel during a turn.
            // Fade in translation only when it clearly exceeds that residual.
            const float noise = c.orbit * (0.001f + 0.2f * std::hypot(m.yaw, m.pitch));
            travel *= std::clamp(std::hypot(m.move[0], m.move[1], m.move[2]) / noise - 1.0f, 0.0f, 1.0f);
        }
        for (int i = 0; i < 3; ++i) v.eye[i] = m.move[i] * travel;
    }
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    v.live_mouse = v.valid = true;
    g_turn_source.store(5, std::memory_order_relaxed);
    return v;
}

View presenter_view(int64_t at, CamParams c, GroupRefresh* step = nullptr) {
    if (c.hold_picture) return View{0, 0, {}, true, true};
    if (c.relative_depth && !c.grouped) return relative_view(c, at, step ? step->end : View{});
    if (c.grouped) {
        // Missing group timing at capture means we must show this picture as drawn.
        if (!c.refresh.grouped) return {};
        int64_t x, y;
        g_input.read(x, y);
        return game_view(at, c, c.refresh, x, y);
    }
    if (c.direct && g_settings.follow_game_camera && !c.base.ok) return {};
    if (g_settings.follow_game_camera && c.base.ok) {
        const double keep = 1.0 - std::clamp(double(g_settings.latency_reduction), 0.0, 1.0);
        // NGX reports when DLSS ran, not when the game sampled input. At 0% the first refresh
        // should therefore show exactly this picture, regardless of how long the GPU took.
        // A UE4 view is aimed from one smoothed delay instead (g_steady_delay). With a picture's own
        // delay each one restarts the motion: at 30 fps and 240 Hz a picture stays 7, 8 or 9 refreshes,
        // and the refresh where the next one appears repeats the view or skips more than twice as far.
        // Its first refresh can then come before its camera: back towards the previous one (camera.cpp).
        const int64_t steady_delay = g_steady_delay.load();
        const bool steady = c.direct && c.ue4 && !c.grouped && keep == 1.0 && c.first_shown && steady_delay > 0;
        const int64_t delay = steady ? steady_delay
            : c.direct && c.first_shown ? std::max<int64_t>(0, c.first_shown - c.base.t) : g_cam_delay.load();
        const int64_t aim = at - int64_t(double(delay) * keep);
        View v;
        // Only add raw mouse counts beyond the game's camera when the camera actually follows the mouse;
        // in a cutscene or menu (follows_mouse() == 0) that would rotate a picture the game does not turn.
        const bool matching = paired_mouse(c);
        const bool mouse = !matching && (!c.direct || keep < 1.0) && mouse_in_use(at) && camera::follows_mouse() == 1;
        const bool move = c.depth && movement_warped();
        const auto timing = matching && camera::follows_mouse() == 1
            ? mouse_timing(c, g_input.last_event_qpc(), g_mouse_moved.load()) : MouseTiming::inactive;
        int64_t x = 0, y = 0;
        if (matching) g_input.read(x, y);
        // The camera is still behind the hand (it eases after the mouse): stay with its counts until it catches up,
        // rather than stepping back to the camera and creeping forward again.
        const bool catching_up = matching && camera::follows_mouse() == 1 &&
            std::abs(x - c.ref_x) + std::abs(y - c.ref_y) >= 3;
        if (timing == MouseTiming::live || catching_up)
            return presenter_mouse_view(at, c, move, float(1.0 - keep), x, y);
        // Once the game has caught up, neither rewind into the last turn
        // nor extrapolate it. Real motion from a later camera still applies.
        const bool stopped = timing == MouseTiming::stopped;
        const int64_t target = stopped ? std::max(aim, c.base.t) : aim;
        float phase = 1.0f;
        bool smooth_pan = false;
        if (camera_view_at(c, target, at, mouse, move, v, false,
                           c.direct && keep == 1.0 ? &phase : nullptr, 0, 0, &smooth_pan, steady, stopped)) {
            v.sampled = v.sampled && target < at;
            if (c.direct) return limit_game_view(c, v, false, phase, keep == 1.0 && smooth_pan);
            auto limited = clamped(c, v);
            if (limited.yaw != v.yaw || limited.pitch != v.pitch)
                add_orbit(c, v.yaw, v.pitch, limited.yaw, limited.pitch, limited.eye);
            return limited;
        }
        if (c.direct || stopped) return {};  // never substitute an unrelated raw turn across a cut or a gap
    }
    int64_t x, y;
    const int64_t delay = aim_delay();
    bool sampled = false;
    if (delay <= 0 || !camera::mouse_at(at - delay, x, y, &sampled)) g_input.read(x, y);
    g_turn_source.store(1, std::memory_order_relaxed);
    View v = mouse_view(c, x, y);
    v.sampled = sampled;
    return c.direct ? limit_game_view(c, v, false) : v;
}

// False when there is no view to warp to (the matrix then shows the picture as it is).
bool write_presenter_matrix(float* dst, const CamParams& c, int64_t now) {
    return write_matrix_view(dst, c, presenter_view(now, c));
}

// For a turn through a small angle a, the exposed fraction at the far edge
// is about a * (1 + tan(fov/2)^2) / (2 * tan(fov/2)). Keep the mouse and
// camera paths on the same budget, including zooms and narrow vertical FOV.
float edge_angle(float tangent, float fraction) {
    return fraction * 2.0f * tangent / (1.0f + tangent * tangent);
}

float edge_budget(const CamParams& c, bool fg) {
    if (c.direct) return c.depth ? 0.018f : 0.0025f;
    return fg && c.depth && c.base.ok ? 0.04f : 0.025f;
}

// Interpolated pictures and unindexed DLSS cameras have uncertain scene timing. Limit the
// exposed edge at a distant plane, with a separate budget for translation at the pivot.
View limit_game_view(const CamParams& c, View v, bool fg, float phase, bool smooth_pan) {
    const bool limited = fg || c.direct || c.relative_depth;
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch) || !finite_matrix(v.eye)) return {};
    // A rotation without the paired depth would briefly move a previously pinned subject.
    if (c.missing_subject_depth) return View{0, 0, {}, v.valid, v.sampled};
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    // With no paired depth even a pure rotation drags the whole foreground across the screen.
    const float fraction = edge_budget(c, fg);
    // Spread the same finite correction across the picture's refreshes. Otherwise
    // a fast pan spends the entire budget on the first one and repeats until the next picture.
    if (phase <= 0) return View{0, 0, {}, v.valid, v.sampled};
    const auto limit = [&](float tangent, float budget) {
        const float edge = edge_angle(tangent, budget);
        return limited ? std::min(c.max_angle, edge) * phase : c.max_angle;
    };
    // A fixed one-degree budget leaves a conspicuous jump on the next game
    // picture. Spend more at the sides only on a protected, continuous pan.
    const bool pan = smooth_pan && !fg && (c.direct || c.relative_depth) && c.depth && c.character_mask && c.orbit >= kThirdPersonPivot;
    // At 30 fps a continuous 155 deg/s turn spans 5.2 degrees per picture.
    // Leave room for the entire step only on a paired and protected UE4 view.
    const bool smooth_ue4 = pan && c.ue4 && !c.grouped;
    const float yaw_limit = limit(tan_x, smooth_ue4 ? 0.11f : pan ? 0.072f : fraction);
    const float pitch_limit = limit(tan_y, smooth_ue4 ? 0.06f : fraction);
    if (!(yaw_limit > 0 && pitch_limit > 0)) return {};
    const float ratio = std::max(std::fabs(v.yaw) / yaw_limit, std::fabs(v.pitch) / pitch_limit);
    // Ease a continuing camera pan into the limit instead of freezing the
    // first refresh that touches it. Mouse reports are bounded individually.
    const float k = fg && ratio > 0.8f ? (1.0f - 0.04f / (ratio - 0.6f)) / ratio
                                       : 1.0f / std::max(1.0f, ratio);
    if (!limited && k == 1.0f) return v;
    // Remove the original orbit, then rebuild it at the limited angles. Clamping just the turn
    // would still translate the camera by the entire unclamped orbit.
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    float scale = k;
    if (limited) {
        const float dist = std::max(c.orbit, 10.0f * c.near_o);
        // At a 3.5 m pivot, 46.7 degree vertical FOV, the old 1.5% clamp
        // allowed only 2.3 cm. A protected 30 Hz stride can be about 20 cm.
        const bool travel = v.travel_phase > 0 && c.ue4 && c.depth && c.character_mask && !fg && !c.grouped;
        const float shift = travel ? 0.18f * v.travel_phase : (c.direct ? 0.015f : 0.03f) * phase;
        const float max_shift = c.direct && !c.depth ? 0.0f : shift * dist * std::min(tan_x, tan_y);
        if (travel) scale = 1.0f;
        const float length = std::sqrt(v.eye[0] * v.eye[0] + v.eye[1] * v.eye[1] + v.eye[2] * v.eye[2]);
        if (length > max_shift) scale = std::min(scale, max_shift / length);
    }
    // A large independent translation must never suppress a valid turn.
    v.yaw *= k;
    v.pitch *= k;
    for (float& d : v.eye) d *= scale;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return v;
}

// Without Frame Generation the game's own latency can be several frames (Monster Hunter Wilds: three or four at
// 60 fps). Following the input all the way there turns a fast pan by many degrees per picture: a wide strip
// of the older frame can become visible at the edge and near objects can appear twice. A picture follows the
// newer input for one game frame at most (16.7 ms at most, as with FG), and the latency setting takes it the rest
// of the way (100%: the newest input, as before).
int64_t game_frame_horizon() {
    const int64_t longest = qpc_freq() / 60;
    const float fps = g_game_fps;
    if (!(fps > 1.0f)) return longest;
    return std::clamp<int64_t>(int64_t(double(qpc_freq()) / double(fps)), qpc_freq() / 1000, longest);
}

// When a picture without FG aims: `now`, or at most its horizon past `start` (its own input) and then the
// latency setting's share of the rest of the way to `now`.
int64_t horizon_aim(const GameTarget& t, int64_t start, int64_t now) {
    if (t.horizon <= 0 || t.reach >= 1.0f || start <= 0) return now;
    const int64_t limit = start + t.horizon;
    if (now <= limit) return now;
    return limit + int64_t(double(now - limit) * double(std::max(t.reach, 0.0f)));
}

// How much of the screen's width the turn of a picture without FG may expose at an edge, at 0%. A higher latency
// setting widens it; 100% leaves only the largest correction.
constexpr float kFrameEdge = 0.072f;

View limit_frame_turn(const CamParams& c, View v, float reach) {
    if (!v.valid || reach >= 1.0f || !std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return v;
    const float budget = kFrameEdge / std::max(1.0f - std::max(reach, 0.0f), 1e-3f);
    const float tan_y = std::tan(c.vfov * 0.5f), tan_x = tan_y * c.aspect;
    const auto limit = [&](float tangent) { return budget * 2.0f * tangent / (1.0f + tangent * tangent); };
    const float k = 1.0f / std::max({1.0f, std::fabs(v.yaw) / limit(tan_x), std::fabs(v.pitch) / limit(tan_y)});
    if (k == 1.0f) return v;
    // The orbit around a third-person character follows the limited turn (see limit_game_view).
    add_orbit(c, v.yaw, v.pitch, 0, 0, v.eye);
    v.yaw *= k;
    v.pitch *= k;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    return v;
}

// The mouse turns the game's camera: counts since the picture's input, not just sensor noise, while the game's camera
// follows the mouse (not in a cutscene or menu).
bool mouse_turned(const CamParams& c, int64_t now, int64_t x, int64_t y) {
    return (x != c.ref_x || y != c.ref_y) && (mouse_in_use(now) || std::abs(x - c.ref_x) + std::abs(y - c.ref_y) >= 3) &&
           camera::follows_mouse() == 1;
}

// Like chasmlol's reflex2-framewarp-reshade (MIT), distinguish the camera
// drawn on this picture from the real frame's camera plus newer mouse input.
// Input at a Reflex marker (or at constants arrival) estimates what the game
// read. Without a paired sample, use measured camera motion when available.
bool fg_uses_mouse(int64_t now, const GameTarget& target, int64_t x, int64_t y) {
    const auto& r = target.real;
    return !target.follow || (r.qpc && camera::follows_mouse() == 1 &&
        (mouse_in_use(now) || std::abs(double(x) - double(r.x)) + std::abs(double(y) - double(r.y)) >= 3));
}

// The largest turn of a picture with this camera, to either side of a view with half-angle tangent `tangent`. With FG,
// or a camera whose input is uncertain, edge_budget sets it, else limit_frame_turn or only the largest correction.
float turn_range(const CamParams& c, float tangent, bool fg, bool own) {
    float edge = edge_budget(c, fg);
    if (!fg && !c.direct && !c.relative_depth) {
        if (own) return c.max_angle;
        edge = kFrameEdge / std::max(1.0f - std::clamp(g_settings.latency_reduction, 0.0f, 1.0f), 1e-3f);
    }
    return std::min(c.max_angle, edge_angle(tangent, edge));
}

// No camera history, game calls or queue operations on the GPU's critical path.
View fg_mouse_view(int64_t now, const CamParams& c, const GameTarget& target, int64_t x, int64_t y) {
    const bool follow = target.follow && c.base.ok;
    const int64_t floor = follow ? c.base.t : c.ref_qpc;
    if (!floor || c.missing_subject_depth || !(c.max_angle > 0) || (target.follow && (!follow || !target.real.qpc))) return {};
    const int64_t aim = now - std::max<int64_t>(target.earlier, 0);
    camera::MouseTravel travel;
    if (aim <= floor || !camera::mouse_window(floor, aim, aim == now, x, y, travel)) return View{0, 0, {}, true, false};
    // The game itself can move the camera meanwhile: a landing, a hit, a shot. Frame Generation spreads that evenly over
    // the group's pictures. Going to the real frame's camera would show all of it in the group's first picture and hold
    // it in the others. Follow only what the mouse did, once the camera turned far more than the mouse can explain.
    auto r = target.real;
    const auto only_mouse = [&](float& to_real, int64_t reference, int64_t own, float per_count) {
        if (!follow || !c.ref_qpc || !(per_count != 0)) return;
        const float mouse = float(double(reference) - double(own)) * per_count;
        const float share = std::fabs(to_real) / (std::fabs(mouse) + 0.5f * std::fabs(per_count)) - 2.0f;
        to_real += (mouse - to_real) * std::clamp(share, 0.0f, 1.0f);
    };
    only_mouse(r.yaw, r.x, c.ref_x, c.yaw_per_count);
    only_mouse(r.pitch, r.y, c.ref_y, c.pitch_per_count);
    const float ty = std::tan(c.vfov * 0.5f);
    const float yaw = turn_range(c, ty * c.aspect, true, false), pitch = turn_range(c, ty, true, false);
    if (!(yaw > 0 && pitch > 0)) return {};
    // Net displacement selects the target. Scale it by the distance travelled
    // since this picture, including both legs of a reversal. Clipping each
    // report separately can make the output oscillate as the source advances.
    // Without samples spanning the picture's input time, only the net angle
    // is known. Don't infer a reversal from two different camera references.
    // Draw Ahead already drew part of that distance. Leave it out: counted
    // twice, the correction shrinks and cannot take back a lead that was too long.
    const bool split = follow && c.ref_qpc && travel.has_start && aim > r.qpc;
    const auto turn = [split](float to_real, int64_t value, int64_t reference, float per_count, double distance, float cap,
                              int64_t lead, int64_t real_lead) {
        const float tail = float(double(value) - double(reference)) * per_count;
        const float angle = to_real + tail;
        const float drawn = float(lead) * per_count, real = float(real_lead) * per_count;
        const float extent = split ? std::fabs(to_real - real + drawn) + std::fabs(tail + real) : std::fabs(angle);
        const float path = std::max(std::fabs(angle), std::max(extent, float(distance) * std::fabs(per_count)) - std::fabs(drawn));
        return path > cap ? angle * (cap / path) : angle;
    };
    View v{turn(follow ? r.yaw : 0, x, follow ? r.x : c.ref_x, c.yaw_per_count, travel.x, yaw, c.ref_lead_x, r.lead_x),
           turn(follow ? r.pitch : 0, y, follow ? r.y : c.ref_y, c.pitch_per_count, travel.y, pitch, c.ref_lead_y, r.lead_y),
           {}, true, false};
    // Draw Ahead guessed where the hand would be a moment after the frame read it. By now that is known: show exactly
    // that moment. What is left of a wrong guess jerks the view from frame to frame. Motion newer than that would use
    // up the limit during a fast turn, just when the next error needs it.
    const auto settle = [&](float to_real, int64_t value, int64_t reference, int64_t ahead, float per_count, float cap, bool vertical, float& out) {
        if (!(ahead > 0) || g_overlay_mode) return;  // (the own presentation froze its picture between refreshes)
        const int64_t then = floor + ahead;
        int64_t known = value;
        if (then < aim) {
            int64_t kx, ky;
            if (!camera::mouse_at(then, kx, ky)) return;
            known = vertical ? ky : kx;
        }
        out = std::clamp(to_real + float(double(known) - double(reference)) * per_count, -cap, cap);
    };
    settle(follow ? r.yaw : 0, x, follow ? r.x : c.ref_x, c.ahead_x, c.yaw_per_count, yaw, false, v.yaw);
    settle(follow ? r.pitch : 0, y, follow ? r.y : c.ref_y, c.ahead_y, c.pitch_per_count, pitch, true, v.pitch);
    if (follow) {
        // The game will not look further than its limit, however far the mouse goes on.
        float low, high;
        camera::look_limits(low, high);
        v.pitch = v.pitch > 0 ? std::min(v.pitch, std::max(high - c.pitch0, 0.0f)) : std::max(v.pitch, std::min(low - c.pitch0, 0.0f));
    }
    if (!std::isfinite(v.yaw) || !std::isfinite(v.pitch)) return {};
    v.fg_mouse = true;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    g_turn_source.store(1, std::memory_order_relaxed);
    return v;
}

View fg_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y) {
    if (fg_uses_mouse(now, target, x, y)) return fg_mouse_view(now, c, target, x, y);
    const int64_t aim = now - std::max<int64_t>(target.earlier, 0);
    if (!c.base.ok || !c.base.t || c.missing_subject_depth || !(c.max_angle > 0)) return {};
    if (aim <= c.base.t) return View{0, 0, {}, true, false};
    // The game moves the camera by itself: a cutscene, a fall, walking with the mouse at rest. The newest camera is the
    // same for the whole group, so going there shows one step per game frame instead of one per picture. Frame
    // Generation already drew the steps in between: leave them. A stick is input, like the mouse: go to the newest, as
    // does a picture without a paired real time or with a controller the add-on cannot see.
    if (!g_overlay_mode && target.follow && target.real.qpc && !camera::unseen_controller() && !camera::stick_in_use()) {
        g_turn_source.store(2, std::memory_order_relaxed);
        return View{0, 0, {}, true, false};
    }
    View v;
    if (!camera_view_at(c, aim, now, false, target.move, v, true, nullptr, x, y)) return {};
    v.sampled = false;  // re-evaluate at submission rather than fixing this while recording
    return limit_game_view(c, v, true);
}

View game_view(int64_t now, CamParams c, const GameTarget& target, int64_t x, int64_t y) {
    if (c.hold_picture) return View{0, 0, {}, true, true};
    if (c.direct && g_settings.follow_game_camera && !c.base.ok) return {};
    if (target.grouped) return fg_view(now, c, target, x, y);
    const bool mouse = mouse_turned(c, now, x, y);
    // Bound the target from this picture's own timestamp, even if another
    // evaluation arrives while its command list is waiting for the GPU.
    if (target.follow && c.base.ok && (c.direct || !mouse)) {
        if (c.direct && now - c.base.t > qpc_freq() / 10) return {};
        const int64_t lead = c.direct ? qpc_freq() * 16 / 1000 : 0;
        const int64_t aim = lead ? std::min(now, c.base.t + lead) : horizon_aim(target, c.base.t, now);
        View v;
        if (!camera_view_at(c, aim, now, mouse, target.move, v, true, nullptr, x, y)) return {};
        v.sampled = false;
        return limit_game_view(c, lead ? v : limit_frame_turn(c, v, target.reach), false);
    }
    g_turn_source.store(1, std::memory_order_relaxed);
    // The counts at the aim, when the history (written every millisecond) covers it; else the live ones.
    const int64_t aim = horizon_aim(target, c.ref_qpc, now);
    int64_t hx = x, hy = y;
    bool covered = false;
    if (aim < now && camera::mouse_at(aim, hx, hy, &covered) && covered) {
        x = hx;
        y = hy;
    }
    View v = mouse_view(c, x, y);
    v.sampled = false;
    return limit_game_view(c, limit_frame_turn(c, v, target.reach), false);
}

// The presenter latches at max(now, due). After the deadline even an interpolated target moves
// on every update. Keep latching if recent queue waits suggest the GPU may miss that deadline.
bool presenter_aim_stable(int64_t due, int64_t now) {
    return g_settings.latency_reduction < 1.0f && due > now && qpc_ms(due - now) > g_pres_gpu_wait_hi.load();
}

// Called with cam_mutex held. The submission-time matrix is already valid.
// Do not touch it again after opening the gate, even if the list is still running.
void finish_fg_mouse(Slot& s, bool update) {
    auto& gate = s.gate;
    if (!gate.armed) return;
    if (update) {
        int64_t x, y;
        g_input.read(x, y);
        const auto at = qpc_now();
        const View v = fg_mouse_view(at, s.cam, s.target, x, y);
        float matrix[32];
        if (v.valid) build_matrix(matrix, s.cam, v);
        update = v.valid && finite_matrix(matrix);
        if (update) {
            store_matrix(s.matrix_ptr, matrix);
            if (g_ahead.follows) g_ahead.able = at;
            s.ahead_time = at;
            s.ahead_view = v;
            if (std::fabs(v.yaw - gate.yaw) > 1e-6f || std::fabs(v.pitch - gate.pitch) > 1e-6f)
                ++g_fg_mouse_changed;
        }
    }
    gate.armed = 0;
    s.active = false;
    if (update) ++g_fg_mouse_late;
    else ++g_fg_mouse_fallback;
    s.show.read = qpc_now();
    gate.go->Signal(gate.value);
    finish_ahead(s);
}

// Called with cam_mutex held. Lets a held picture go to the screen.
void let_go(Slot& s) {
    if (!s.show.armed) return;
    s.show.armed = 0;
    s.show.go->Signal(s.show.value);
}

// A temporarily stalled latch thread must not keep the present queue waiting.
// Never race a matrix write or open a newer slot merely because an older one expired.
void release_stale_fg_gates(int64_t now) {
    for (Slot& s : g_dev.slots) {
        if (!s.active.load(std::memory_order_acquire) && !s.showing.load(std::memory_order_acquire)) continue;
        std::unique_lock<std::mutex> lock(s.cam_mutex, std::try_to_lock);
        if (lock && s.gate.armed && now - s.gate.armed >= qpc_freq() / 10)
            finish_fg_mouse(s, false);
        if (lock && now - s.show.armed >= qpc_freq() / 10) let_go(s);
    }
}

// Like chasmlol's in-game warp, wait on the GPU only at the boundary between
// game rendering and reprojection. A slot has no dependency on another queue,
// another picture, the presenter, or work in the next Present callback.
bool arm_fg_mouse(ID3D12CommandQueue* queue, Slot& s, const CamParams& cam, const GameTarget& target, const View& submitted) {
    auto& gate = s.gate;
    if (!g_latch_thread || !g_latch_wake || g_latch_stop || gate.unavailable || !target.grouped ||
        cam.hold_picture || cam.missing_subject_depth || !(target.follow ? target.real.qpc : cam.ref_qpc)) return false;
    if (!gate.ready || !gate.go) {
        if (FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.ready))) ||
            FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate.go)))) {
            gate.unavailable = true;
            return false;
        }
    }
    const uint64_t value = ++gate.value;
    if (FAILED(queue->Signal(gate.ready.Get(), value)) ||
        FAILED(gate.ready->SetEventOnCompletion(value, g_latch_wake))) {
        gate.unavailable = true;
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        if (g_latch_stop) return false;
        s.cam = cam;
        s.target = target;
        s.ahead_time = qpc_now();
        s.ahead_lag = target.earlier;
        s.ahead_view = submitted;
        gate.yaw = submitted.yaw;
        gate.pitch = submitted.pitch;
        gate.armed = qpc_now();
        s.active = true;
    }
    // The arrival event may have fired before the slot was published.
    if (gate.ready->GetCompletedValue() >= value) SetEvent(g_latch_wake);
    if (SUCCEEDED(queue->Wait(gate.go.Get(), value))) return true;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    gate.unavailable = true;
    finish_fg_mouse(s, false);
    return true;  // published and already accounted for, including a possible early arrival
}

// The next moment the latch thread must not miss (only that thread uses it).
int64_t g_latch_due = INT64_MAX;

// The picture's list is submitted and g_dev.fence follows it. Has the latch thread note when it is done, and keeps it
// from the screen until `due`. DLSS-G presents on a queue of its own: the game renders on while a picture waits there.
void time_picture(ID3D12CommandQueue* queue, Slot& s, bool generated, int64_t handed, int64_t due) {
    if (!g_latch_thread || !g_latch_wake || g_latch_stop) return;
    auto& show = s.show;
    bool hold = due > qpc_now() && !show.unavailable;
    if (hold && !show.go && FAILED(g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&show.go)))) {
        show.unavailable = true;
        hold = false;
    }
    const uint64_t fence = g_dev.fence_next;
    if (FAILED(g_dev.fence->SetEventOnCompletion(fence, g_latch_wake))) return;
    uint64_t value = 0;
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        show.generated = generated;
        show.handed = handed;
        show.fence = fence;
        show.done = 0;
        show.due = hold ? due : 0;
        if (hold) {
            value = ++show.value;
            show.armed = qpc_now();
        }
        s.showing.store(true, std::memory_order_release);
    }
    if (!hold) return;
    if (FAILED(queue->Wait(show.go.Get(), value))) {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        let_go(s);
        show.unavailable = true;
    }
    SetEvent(g_latch_wake);  // it may be asleep for longer than this picture waits
}

bool show_slot(Slot& s, uint64_t done, int64_t now) {
    if (!s.showing.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    auto& show = s.show;
    if (!show.done && done >= show.fence) show.done = now;
    if (show.armed) {
        if (now >= show.due || g_latch_stop) let_go(s);
        else g_latch_due = std::min(g_latch_due, show.due);
    }
    if (show.armed || !show.done) return true;
    s.showing.store(false, std::memory_order_release);
    return false;
}

// Called with cam_mutex held, once the slot's last picture is done: what it took.
void note_times(Slot& s, int index) {
    let_go(s);
    s.showing = false;
    auto& show = s.show;
    auto& t = g_fg.times[show.generated ? 0 : 1];
    uint64_t v[kStamps] = {};
    bool have_ts = false;
    if (s.timed) {
        s.timed = false;
        void* data = nullptr;
        const SIZE_T at = SIZE_T(index) * kStamps * sizeof(uint64_t);
        D3D12_RANGE range{at, at + kStamps * sizeof(uint64_t)}, none{0, 0};
        if (SUCCEEDED(g_dev.ts_readback->Map(0, &range, &data)) && data) {
            std::memcpy(v, static_cast<const char*>(data) + at, sizeof(v));
            g_dev.ts_readback->Unmap(0, &none);
            have_ts = v[1] >= v[0] && v[2] >= v[1] && g_dev.ts_freq;
        }
    }
    // A picture with no gate still has the time its list started on the GPU.
    if (have_ts && g_dev.ts_cpu && !show.ready)
        show.ready = show.read =
            int64_t(double(g_dev.ts_cpu) + (double(v[0]) - double(g_dev.ts_gpu)) * double(qpc_freq()) / double(g_dev.ts_freq));
    if (show.handed && show.ready && show.read && show.done > show.read) {
        const int64_t ready = std::max<int64_t>(show.ready - show.handed, 0), work = show.done - show.read;
        g_fg.pace.add(ready, work);
        ++t.pictures;
        t.ready += ready;
        t.work += work;
        if (show.due > show.done) t.held += show.due - show.done;
        else if (show.due) ++t.late;
    }
    show.handed = show.ready = show.read = show.done = show.due = show.read_due = 0;
    if (!have_ts) return;
    ++t.stamped;
    t.before += double(v[1] - v[0]) * 1000 / double(g_dev.ts_freq);
    t.warp += double(v[2] - v[1]) * 1000 / double(g_dev.ts_freq);
}

bool latch_slot(Slot& s, uint64_t done, int64_t now, int64_t x, int64_t y) {
    if (!s.active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    if (!s.active.load(std::memory_order_relaxed)) return false;
    if (s.gate.armed) {
        const uint64_t ready = s.gate.ready->GetCompletedValue();
        const bool stale = ready == UINT64_MAX || g_latch_stop || now - s.gate.armed >= qpc_freq() / 10;
        if (!stale && ready < s.gate.value) return true;
        if (!stale) {
            if (!s.show.ready) s.show.ready = now;
            if (now < s.show.read_due) {
                g_latch_due = std::min(g_latch_due, s.show.read_due);
                return true;
            }
        }
        finish_fg_mouse(s, !stale);
        return false;
    }
    if (done >= s.fence_value) {
        finish_ahead(s);
        s.active.store(false, std::memory_order_relaxed);
        return false;
    }
    const View view = game_view(now, s.cam, s.target, x, y);
    if (write_matrix_view(s.matrix_ptr, s.cam, view)) {
        s.ahead_time = now;
        s.ahead_lag = now - horizon_aim(s.target, s.cam.ref_qpc, now);
        s.ahead_view = view;
    }
    return true;
}

bool latch_presenter_slot(PSlot& s, uint64_t done, int64_t now) {
    if (!s.active.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(s.cam_mutex);
    if (!s.active.load(std::memory_order_relaxed)) return false;
    if (done >= s.fence_value) {
        s.active.store(false, std::memory_order_relaxed);
        return false;
    }
    write_presenter_matrix(s.matrix_ptr, s.cam, std::max(now, s.target));
    return true;
}

bool latch_once() {
    int64_t x, y;
    g_input.read(x, y);
    const int64_t now = qpc_now();
    int64_t lx, ly;
    g_input.lead(lx, ly);
    camera::record_mouse(now, x, y, lx, ly);
    // Moved, not just nudged: a few counts from where it last moved (sensor noise, a bumped desk stay below).
    static int64_t anchor_x = 0, anchor_y = 0;
    const int64_t moved = (x > anchor_x ? x - anchor_x : anchor_x - x) + (y > anchor_y ? y - anchor_y : anchor_y - y);
    if (moved >= 3) {
        anchor_x = x;
        anchor_y = y;
        g_mouse_moved = now;
    }
    bool any = false;
    if (g_dev.ready.load(std::memory_order_acquire)) {
        const uint64_t done = g_dev.fence->GetCompletedValue();
        if (done == UINT64_MAX) {
            report_device_loss();
            return false;
        }
        for (Slot& s : g_dev.slots) {
            any |= latch_slot(s, done, now, x, y);
            any |= show_slot(s, done, now);
        }
    }
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    if (g_pres.ready.load(std::memory_order_acquire)) {
        const uint64_t done = g_pres.fence->GetCompletedValue();
        for (PSlot& s : g_pres.slots) any |= latch_presenter_slot(s, done, now);
    }
    return any;
}

DWORD WINAPI latch_main(void* module) {
    hooks::ignore_markers_on_this_thread();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer) timer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
    while (!g_latch_stop.load()) {
        g_latch_due = INT64_MAX;
        const bool busy = latch_once();
        int64_t wait = busy ? 5000 : 10000;  // 0.5 ms while a frame waits for the GPU, else 1 ms
        if (g_latch_due != INT64_MAX) {
            // The timer can be half a millisecond late: spend the last stretch awake.
            const double left = qpc_ms(g_latch_due - qpc_now());
            if (left < 0.7) {
                while (qpc_now() < g_latch_due && !g_latch_stop.load() && WaitForSingleObject(g_latch_wake, 0) == WAIT_TIMEOUT)
                    YieldProcessor();
                continue;
            }
            wait = std::min(wait, int64_t((left - 0.4) * 10000));
        }
        LARGE_INTEGER due;
        due.QuadPart = -wait;
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) {
            const HANDLE waits[] = {timer, g_latch_wake};
            WaitForMultipleObjects(g_latch_wake ? 2 : 1, waits, FALSE, 20);
        } else if (g_latch_wake)
            WaitForSingleObject(g_latch_wake, 1);
        else
            Sleep(1);
    }
    if (timer) CloseHandle(timer);
    if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

HANDLE start_thread(LPTHREAD_START_ROUTINE fn) {
    HMODULE self = nullptr;  // the thread keeps the add-on loaded until it ends
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(fn), &self);
    HANDLE t = CreateThread(nullptr, 0, fn, self, 0, nullptr);
    if (!t && self) FreeLibrary(self);
    return t;
}

void start_latch() {
    if (g_latch_thread) return;
    g_latch_stop = false;
    g_latch_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_latch_thread = start_thread(latch_main);
    if (!g_latch_thread && g_latch_wake) {
        CloseHandle(g_latch_wake);
        g_latch_wake = nullptr;
    }
}

void stop_latch() {
    if (!g_latch_thread) {
        reset_ahead();
        return;
    }
    g_latch_stop = true;
    if (g_latch_wake) SetEvent(g_latch_wake);
    for (Slot& s : g_dev.slots) {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        finish_fg_mouse(s, false);
        let_go(s);
    }
    WaitForSingleObject(g_latch_thread, 2000);
    CloseHandle(g_latch_thread);
    g_latch_thread = nullptr;
    if (g_latch_wake) CloseHandle(g_latch_wake);
    g_latch_wake = nullptr;
    reset_ahead();
    camera::clear_mouse_history();  // never interpolate across a device restart
    g_mouse_moved = 0;
}

// ----------------------------------------------------------------------------------------------------
// Latewarp through the game's NGX context
// ----------------------------------------------------------------------------------------------------

int seh_release(int (*fn)(NVSDK_NGX_Handle*), NVSDK_NGX_Handle* h) {
    __try {
        return fn(h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}
int seh_destroy(int (*fn)(NVSDK_NGX_Parameter*), NVSDK_NGX_Parameter* p) {
    __try {
        return fn(p);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return -1;
    }
}

void release_latewarp(bool params_too) {
    const hooks::NgxApi* api = hooks::ngx();
    const bool loaded = GetModuleHandleW(L"_nvngx.dll") || GetModuleHandleW(L"nvngx.dll");
    if (g_lw.handle && api && loaded) {
        std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
        seh_release(api->release_feature, g_lw.handle);
    }
    hooks::set_own_handle(nullptr);
    g_lw.handle = nullptr;
    g_lw.w = g_lw.h = 0;
    g_lw.fixed_failed = false;
    reset_routes();
    if (params_too) {
        if (g_lw.params && api && loaded) {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            seh_destroy(api->destroy_parameters, g_lw.params);
        }
        g_lw.params = nullptr;
    }
}

// `idle` waits until no submitted work of the calling path uses the feature any more.
bool ensure_latewarp(ID3D12GraphicsCommandList* list, uint32_t w, uint32_t h, bool (*idle)()) {
    const hooks::NgxApi* api = hooks::ngx();
    if (!api) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "the game's NGX library is not loaded yet");
        return false;
    }
    if (g_lw.handle && g_lw.w == w && g_lw.h == h) return true;
    if (g_lw.handle) {
        if (!idle()) return false;
        release_latewarp(false);
    }
    if (ms_since(g_lw.retry_qpc) < 3000.0) return false;  // after a failure
    g_lw.retry_qpc = qpc_now();
    if (!g_lw.params) {
        NVSDK_NGX_Parameter* p = nullptr;
        int r;
        {
            std::lock_guard<std::recursive_mutex> lock(hooks::ngx_mutex());
            r = api->allocate_parameters(&p);
        }
        if (!NVSDK_NGX_SUCCEED(r) || !p) {
            std::snprintf(g_lw.status, sizeof(g_lw.status), "NGX AllocateParameters failed: 0x%08X %s", unsigned(r),
                          ngx_result_hint(unsigned(r)));
            logf(Log::error, "%s", g_lw.status);
            return false;
        }
        g_lw.params = p;
    }
    g_lw.params->Set("Latewarp.Output.Width", w);
    g_lw.params->Set("Latewarp.Output.Height", h);
    NVSDK_NGX_Handle* handle = nullptr;
    const int r = api->create(list, kLatewarpFeature, g_lw.params, &handle);
    if (!NVSDK_NGX_SUCCEED(r) || !handle) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "creating Frame Warp failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) logf(Log::error, "%s", g_lw.status);
        g_lw.last_error = unsigned(r);
        return false;
    }
    g_lw.handle = handle;
    g_lw.w = w;
    g_lw.h = h;
    g_lw.last_error = 0;
    hooks::set_own_handle(handle);
    std::snprintf(g_lw.status, sizeof(g_lw.status), "created (%ux%u)", w, h);
    logf(Log::info, "Frame Warp (Latewarp) created on the game's NGX context, %ux%u", w, h);
    return true;
}

void set_subrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[96];
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.X", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key);
    p->Set(name, 0u);
    std::snprintf(name, sizeof(name), "%s.Subrect.Width", key);
    p->Set(name, w);
    std::snprintf(name, sizeof(name), "%s.Subrect.Height", key);
    p->Set(name, h);
}

struct WarpInputs {
    ID3D12Resource* out = nullptr;      // UNORDERED_ACCESS
    ID3D12Resource* hudless = nullptr;  // shader readable
    ID3D12Resource* ui = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* mask = nullptr;
    ID3D12Resource* matrix = nullptr;   // the matrix buffer the GPU reads (late-latched)
    WarpRoute route = WarpRoute::off;
    uint32_t w = 0, h = 0;
};

// Evaluate a candidate only when it could replace a late update. In Auto, a timestamp in the
// past is insufficient: the game can still be computing that pose or the mouse history can be short.
template <typename Sample>
WarpRoute select_route(const CamParams& c, uint32_t height, uint64_t frame, int64_t now, bool can_sample, Sample sample) {
    const int mode = std::clamp(g_settings.clean_warp, 0, 2);
    const bool was_clean = g_lw.routes.begin(mode, frame, now);
    if (!mode) return WarpRoute::off;
    if (g_lw.fixed_failed) return WarpRoute::unsupported;
    // A zero-turn first refresh and its moving repeats must agree on depth edges.
    if (mode == 1 && c.depth && g_settings.follow_game_camera &&
        (c.direct || c.relative_depth || (c.grouped && c.orbit >= kThirdPersonPivot))) return WarpRoute::stable_depth;
    if (mode == 1 && !can_sample) return WarpRoute::live;
    const View v = sample();
    if (!v.valid) return WarpRoute::invalid;
    if (mode == 1 && !v.sampled) return WarpRoute::live;
    return clean_route(c, v, height, was_clean, g_lw.fixed);
}

// NGX parameters are reused. Clear both directions explicitly so a previous view cannot leak
// into a later evaluation when the camera source changes.
template <typename Params>
void bind_camera(Params* p, ID3D12Resource* matrix, float* cameras) {
    p->Set("Latewarp.MatrixBuffer", cameras ? nullptr : static_cast<void*>(matrix));
    p->Set("Latewarp.WorldToViewMatrix", static_cast<void*>(cameras));
    p->Set("Latewarp.ViewToClipMatrix", cameras ? static_cast<void*>(cameras + 16) : nullptr);
    p->Set("Latewarp.PrevRenderedWorldToViewMatrix", cameras ? static_cast<void*>(cameras + 32) : nullptr);
    p->Set("Latewarp.PrevRenderedViewToClipMatrix", cameras ? static_cast<void*>(cameras + 48) : nullptr);
}

bool evaluate_latewarp(ID3D12GraphicsCommandList* list, const WarpInputs& in) {
    const hooks::NgxApi* api = hooks::ngx();
    NVSDK_NGX_Parameter* p = g_lw.params;
    if (!api || !p || !g_lw.handle) return false;
    p->Set("Latewarp.Backbuffer", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.HudlessColor", in.hudless);
    p->Set("Latewarp.UIColorAlpha", in.ui);
    p->Set("Depth", in.depth);
    p->Set("MotionVectors", static_cast<ID3D12Resource*>(nullptr));
    p->Set("Latewarp.NoWarpMask", in.mask);
    p->Set("Output", in.out);
    set_subrect(p, "Latewarp.Output", in.w, in.h);
    set_subrect(p, "Latewarp.HudlessColor", in.w, in.h);
    set_subrect(p, "Latewarp.Depth", in.w, in.h);
    set_subrect(p, "Latewarp.UIColorAlpha", in.ui ? in.w : 0u, in.ui ? in.h : 0u);
    set_subrect(p, "Latewarp.NoWarpMask", in.mask ? in.w : 0u, in.mask ? in.h : 0u);
    set_subrect(p, "Latewarp.Backbuffer", 0u, 0u);
    set_subrect(p, "Latewarp.MV", 0u, 0u);
    bind_camera(p, in.matrix, in.route == WarpRoute::clean ? g_lw.fixed.cameras : nullptr);
    p->Set("Latewarp.DepthInverted", 0u);  // the stand-in depth is constant; a pure rotation does not depend on it
    p->Set("Latewarp.EvalFlags", 0u);
    p->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    p->Set("Latewarp.IsRenderedFrame", 0u);
    p->Set("Latewarp.FrameID", ++g_lw.frame_id);
    p->Set("Jitter.Offset.X", 0.0f);
    p->Set("Jitter.Offset.Y", 0.0f);
    const auto start = qpc_now();
    const int r = api->evaluate(list, g_lw.handle, p);
    const double elapsed = ms_since(start);
    if (elapsed >= 20.0) {
        struct SlowCalls { unsigned count = 0; double peak = 0.0; int64_t last = 0; };
        static SlowCalls by_mode[2];
        auto& slow = by_mode[g_overlay_mode];
        ++slow.count;
        slow.peak = std::max(slow.peak, elapsed);
        if (!slow.last || ms_since(slow.last) >= 2000.0) {
            logf(Log::warning, "Latewarp NGX EvaluateFeature: %u calls >= 20 ms, peak %.1f ms (%s, game entry point)",
                 slow.count, slow.peak, g_overlay_mode ? "own presentation" : "game frames");
            slow = {0, 0.0, qpc_now()};
        }
    }
    if (!NVSDK_NGX_SUCCEED(r)) {
        std::snprintf(g_lw.status, sizeof(g_lw.status), "evaluate failed: 0x%08X %s", unsigned(r), ngx_result_hint(unsigned(r)));
        if (unsigned(r) != g_lw.last_error) logf(Log::error, "Frame Warp %s", g_lw.status);
        g_lw.last_error = unsigned(r);
        if (in.route == WarpRoute::clean) {
            // The failed call could have recorded commands. Use a fresh list on the next picture.
            g_lw.fixed_failed = true;
            logf(Log::warning, "Fixed cameras failed, keeping late updates until Frame Warp is recreated");
        }
        return false;
    }
    if (g_lw.last_error) std::snprintf(g_lw.status, sizeof(g_lw.status), "running (%ux%u)", in.w, in.h);
    g_lw.last_error = 0;
    return true;
}

// ----------------------------------------------------------------------------------------------------
// Device objects
// ----------------------------------------------------------------------------------------------------

void stop_presenter();

void teardown() {
    stop_presenter();
    g_rtss_fallback = false;
    camera::clear_batches();
    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    stop_latch();
    wait_idle();
    release_latewarp(true);
    {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        std::lock_guard<std::mutex> sets_lock(g_sets_mutex);
        g_frame = Frame{};
        for (auto& e : g_fg_hud) e = {};
        g_fg_repair = {};
        g_hud_latest = -1;
        g_pub.latest = g_pub.reading = -1;
        g_pub.wanted_until = 0;
        ++g_pub.generation;
    }
    {
        std::lock_guard<std::mutex> lock(g_tags_mutex);
        g_tags_hudless = TagRing{};
        g_tags_draw = TagRing{};
        g_tags_depth = TagRing{};
        g_tags_motion = TagRing{};
        g_tags_ui = TagRing{};
        g_tags_alpha = TagRing{};
        g_sl_depth_qpc = 0;
        g_snapshot_depth_qpc = 0;
    }
    {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        for (DepthEntry& e : g_depth) e = DepthEntry{};
        g_depth_latest = -1;
        g_depth_next = 0;
        g_depth_busy = 0;
        if (g_dev.depth_done) g_dev.depth_progress->Unmap(0, nullptr);
        g_dev.depth_done = nullptr;
        g_dev.depth_progress.Reset();
        g_dev.depth_marker_support = 0;
        g_fg.direct_camera = {};
        g_fg.prev_ok = g_fg.current_ok = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_grave_mutex);
        g_grave.clear();
    }
    g_dev.ready = false;
    for (Slot& s : g_dev.slots) {
        s.active = false;
        s.gate = {};
        s.show = {};
        s.showing = false;
        s.timed = false;
        if (s.matrix && s.matrix_ptr) s.matrix->Unmap(0, nullptr);
        s.matrix_ptr = nullptr;
        s.matrix.Reset();
        s.stats.Reset();
        s.readback.Reset();
        s.near_score.Reset();
        s.near_pending = false;
        s.list.Reset();
        s.allocator.Reset();
        s.exec = nullptr;
        for (auto& h : s.held) h.Reset();
        s.fence_value = 0;
        s.stats_pending = false;
        s.probe_qpc = 0;
    }
    g_dev.pso_depth_copy.Reset();
    g_dev.pso_fg_hud.Reset();
    g_dev.pso_fg_mend.Reset();
    g_dev.pso_fg_field.Reset();
    g_dev.pso_fg_gather.Reset();
    g_dev.pso_fg_settle.Reset();
    g_dev.pso_fg_spread.Reset();
    g_dev.pso_depth_convert.Reset();
    g_dev.pso_fill.Reset();
    g_dev.pso_coverage.Reset();
    g_dev.pso_mask.Reset();
    g_dev.pso_blit.Reset();
    g_dev.pso_compose.Reset();
    g_dev.pso_near_mask.Reset();
    g_dev.pso_near_split.Reset();
    g_dev.pso_character_mask.Reset();
    g_dev.pso_character_phase.Reset();
    g_dev.pso_match_hud.Reset();
    g_dev.compose_format = DXGI_FORMAT_UNKNOWN;
    g_dev.blit_format = DXGI_FORMAT_UNKNOWN;
    g_dev.cs_rs.Reset();
    g_dev.fg_rs.Reset();
    g_dev.gfx_rs.Reset();
    g_dev.heap.Reset();
    g_dev.rtv_heap.Reset();
    g_dev.zeros.Reset();
    g_dev.ts_heap.Reset();
    g_dev.ts_readback.Reset();
    g_dev.ts_freq = 0;
    g_dev.ts_gpu = g_dev.ts_cpu = 0;
    g_dev.fence.Reset();
    if (g_dev.fence_event) CloseHandle(g_dev.fence_event);
    g_dev.fence_event = nullptr;
    g_dev.fence_next = 0;
    g_dev.fence_queue = nullptr;
    g_dev.fence_failed = false;
    g_dev.removed = false;
    g_dev.next_slot = 0;
    g_dev.dev.Reset();
    g_dev.native = nullptr;
    g_dev.proxy = false;
}

bool init_device(ID3D12Device* native, char* why, size_t why_size) {
    if (g_dev.ready.load()) return true;
    ComPtr<ID3D12Device> dev;
    {
        std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
        dev = g_ngx_device;
    }
    if (!dev) {
        std::snprintf(why, why_size, "waiting for the game's first DLSS frame (turn DLSS on)");
        return false;
    }
    static int64_t last_failure = 0;
    static char last_why[256] = "";
    if (ms_since(last_failure) < 5000.0) {
        std::snprintf(why, why_size, "%s (retrying)", last_why);
        return false;
    }
    if (!compile_shaders()) {
        std::snprintf(why, why_size, "shader compilation failed (see ReShade.log)");
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        last_failure = qpc_now();
        return false;
    }

    std::unique_lock<std::shared_mutex> dev_lock(g_dev_lock);
    g_dev.native = native;
    g_dev.dev = dev;
    g_dev.proxy = dev.Get() != g_dev.native;
    const auto fail = [&](const char* what, HRESULT hr) {
        std::snprintf(why, why_size, "%s failed (0x%08X)", what, unsigned(hr));
        std::snprintf(last_why, sizeof(last_why), "%s", why);
        logf(Log::error, "%s", why);
        last_failure = qpc_now();
        dev_lock.unlock();
        teardown();
        return false;
    };
    HRESULT hr;

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kHeapSize;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(hr = dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&g_dev.heap)))) return fail("CreateDescriptorHeap", hr);
    g_dev.cpu0 = g_dev.heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.gpu0 = g_dev.heap->GetGPUDescriptorHandleForHeapStart();
    g_dev.inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC rd{};
    rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    rd.NumDescriptors = kRtvs;
    if (FAILED(hr = dev->CreateDescriptorHeap(&rd, IID_PPV_ARGS(&g_dev.rtv_heap)))) return fail("CreateDescriptorHeap (RTV)", hr);
    g_dev.rtv0 = g_dev.rtv_heap->GetCPUDescriptorHandleForHeapStart();
    g_dev.rtv_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

    // Every table entry gets a null descriptor first.
    for (UINT i = 0; i < kHeapSize; ++i) {
        bool uav = false;
        if (i < kDepthBase) {
            uav = slot_descriptor_is_uav(i % kSlotDescriptors);
        } else if (i < kFgHudBase) {
            uav = (i - kDepthBase) % kDepthSetSize >= 4;
        } else if (i < kPresBase) {
            uav = (i - kFgHudBase) % kFgSetSize >= 4;
        }
        if (uav)
            write_uav(i, nullptr, DXGI_FORMAT_R32_FLOAT);
        else
            write_srv(i, nullptr, DXGI_FORMAT_R8G8B8A8_UNORM);
    }

    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.coverage->GetBufferPointer(), g_blobs.coverage->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.cs_rs))))
        return fail("CreateRootSignature (compute)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.gfx_rs))))
        return fail("CreateRootSignature (graphics)", hr);
    const auto compute_pso = [&](ID3DBlob* cs, ComPtr<ID3D12PipelineState>& out, ID3D12RootSignature* signature = nullptr) {
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = signature ? signature : g_dev.cs_rs.Get();
        d.CS = {cs->GetBufferPointer(), cs->GetBufferSize()};
        return dev->CreateComputePipelineState(&d, IID_PPV_ARGS(&out));
    };
    if (FAILED(hr = compute_pso(g_blobs.depth_copy.Get(), g_dev.pso_depth_copy))) return fail("CreateComputePipelineState (depth)", hr);
    if (FAILED(hr = dev->CreateRootSignature(0, g_blobs.fg_hud->GetBufferPointer(), g_blobs.fg_hud->GetBufferSize(),
                                             IID_PPV_ARGS(&g_dev.fg_rs))) ||
        FAILED(hr = compute_pso(g_blobs.fg_field.Get(), g_dev.pso_fg_field, g_dev.fg_rs.Get())) ||
        FAILED(hr = compute_pso(g_blobs.fg_gather.Get(), g_dev.pso_fg_gather, g_dev.fg_rs.Get())) ||
        FAILED(hr = compute_pso(g_blobs.fg_settle.Get(), g_dev.pso_fg_settle, g_dev.fg_rs.Get())) ||
        FAILED(hr = compute_pso(g_blobs.fg_spread.Get(), g_dev.pso_fg_spread, g_dev.fg_rs.Get())) ||
        FAILED(hr = compute_pso(g_blobs.fg_mend.Get(), g_dev.pso_fg_mend, g_dev.fg_rs.Get())) ||
        FAILED(hr = compute_pso(g_blobs.fg_hud.Get(), g_dev.pso_fg_hud, g_dev.fg_rs.Get())))  // last: the others exist too
        logf(Log::warning, "DLSS-G HUD snapshot unavailable (0x%08X)", unsigned(hr));
    if (FAILED(hr = compute_pso(g_blobs.depth_convert.Get(), g_dev.pso_depth_convert)))
        return fail("CreateComputePipelineState (depth conversion)", hr);
    if (FAILED(hr = compute_pso(g_blobs.fill.Get(), g_dev.pso_fill))) return fail("CreateComputePipelineState (fill)", hr);
    if (FAILED(hr = compute_pso(g_blobs.coverage.Get(), g_dev.pso_coverage))) return fail("CreateComputePipelineState (coverage)", hr);
    if (FAILED(hr = compute_pso(g_blobs.mask.Get(), g_dev.pso_mask))) return fail("CreateComputePipelineState (mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.near_mask.Get(), g_dev.pso_near_mask)) ||
        FAILED(hr = compute_pso(g_blobs.near_split.Get(), g_dev.pso_near_split))) return fail("CreateComputePipelineState (near mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.character_mask.Get(), g_dev.pso_character_mask)))
        return fail("CreateComputePipelineState (character mask)", hr);
    if (FAILED(hr = compute_pso(g_blobs.character_phase.Get(), g_dev.pso_character_phase)))
        logf(Log::warning, "FG character projection unavailable (0x%08X)", unsigned(hr));
    if (FAILED(hr = compute_pso(g_blobs.match_hud.Get(), g_dev.pso_match_hud)))
        logf(Log::warning, "FG HUD matching unavailable (0x%08X)", unsigned(hr));

    for (Slot& s : g_dev.slots) {
        if (FAILED(hr = dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
            return fail("CreateCommandAllocator", hr);
        if (FAILED(hr = make_list(s.allocator.Get(), s.list, s.exec))) return fail("creating a command list", hr);
        s.exec->SetName(L"Reflex2Warp game frame or capture");
        // (The warp's cameras, then those record_compose fills the holes behind the HUD with.)
        s.matrix = make_buffer(2 * kMatrixBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                               L"Reflex2Warp matrix buffer");
        s.stats = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                              L"Reflex2Warp statistics");
        s.readback = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                                 L"Reflex2Warp statistics readback");
        s.near_score = make_buffer(kProofBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST,
                                   L"Reflex2Warp near scenery readback");
        if (!s.matrix || !s.stats || !s.readback || !s.near_score) return fail("creating buffers", E_OUTOFMEMORY);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = s.matrix->Map(0, &none, &p)) || !p) return fail("mapping the matrix buffer", hr);
        s.matrix_ptr = static_cast<float*>(p);
        write_matrix(s.matrix_ptr, CamParams{}, 0, 0);
        s.fence_value = 0;
        s.active = false;
    }
    g_dev.zeros = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                              L"Reflex2Warp zeros");
    if (!g_dev.zeros) return fail("creating buffers", E_OUTOFMEMORY);
    {
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = g_dev.zeros->Map(0, &none, &p)) || !p) return fail("mapping a buffer", hr);
        std::memset(p, 0, kStatsBytes);
        g_dev.zeros->Unmap(0, nullptr);
    }
    // The fence is signalled on the native present queue.
    if (FAILED(hr = g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_dev.fence)))) return fail("CreateFence", hr);
    g_dev.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_dev.fence_next = 0;
    {
        // (Measurements only: without them the warp works the same.)
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = kSlots * kStamps;
        g_dev.ts_readback = make_buffer(qh.Count * sizeof(uint64_t), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                        D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp timestamps");
        if (g_dev.ts_readback) dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&g_dev.ts_heap));
    }
    D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) &&
        options.WriteBufferImmediateSupportFlags) {
        g_dev.depth_progress = make_buffer(sizeof(uint32_t) * (kDepthEntries + kFgHudSlots), D3D12_HEAP_TYPE_READBACK,
                                          D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp DLSS copy completion");
        void* ptr = nullptr;
        if (g_dev.depth_progress && SUCCEEDED(g_dev.depth_progress->Map(0, nullptr, &ptr))) {
            g_dev.depth_done = static_cast<const volatile uint32_t*>(ptr);
            g_dev.depth_marker_support = options.WriteBufferImmediateSupportFlags;
        }
    }
    if (!g_dev.depth_done) logf(Log::warning, "GPU completion markers unavailable, skipping DLSS depth and UI fallbacks during FG");
    g_dev.next_slot = 0;
    for (int i = 0; i < 2; ++i) {
        g_hud_frame[i] = ~0ull;
        g_hud_source[i] = 0;
    }
    g_hud_latest = -1;
    g_dev.ready = true;
    dev_lock.unlock();
    start_latch();
    logf(Log::info, "device objects created (%s device)", g_dev.proxy ? "ReShade proxy" : "native");
    return true;
}

// A full-screen pass with the blit's vertex shader and root signature, writing `count` render targets.
ComPtr<ID3D12PipelineState> make_gfx_pso(ID3DBlob* ps, const DXGI_FORMAT* formats, UINT count) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = g_dev.gfx_rs.Get();
    d.VS = {g_blobs.blit_vs->GetBufferPointer(), g_blobs.blit_vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    D3D12_RENDER_TARGET_BLEND_DESC rt{};
    rt.BlendEnable = FALSE;
    rt.LogicOpEnable = FALSE;
    rt.SrcBlend = D3D12_BLEND_ONE;
    rt.DestBlend = D3D12_BLEND_ZERO;
    rt.BlendOp = D3D12_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D12_BLEND_ONE;
    rt.DestBlendAlpha = D3D12_BLEND_ZERO;
    rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    rt.LogicOp = D3D12_LOGIC_OP_NOOP;
    rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.DepthStencilState.DepthEnable = FALSE;
    d.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    d.DepthStencilState.StencilEnable = FALSE;
    d.DepthStencilState.StencilReadMask = 0xFF;
    d.DepthStencilState.StencilWriteMask = 0xFF;
    const D3D12_DEPTH_STENCILOP_DESC keep = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                             D3D12_COMPARISON_FUNC_ALWAYS};
    d.DepthStencilState.FrontFace = keep;
    d.DepthStencilState.BackFace = keep;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = count;
    for (UINT i = 0; i < count; ++i) {
        d.BlendState.RenderTarget[i] = rt;
        d.RTVFormats[i] = formats[i];
    }
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    const HRESULT hr = g_dev.dev->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) logf(Log::error, "CreateGraphicsPipelineState (format %d, %u targets) failed: 0x%08X", int(formats[0]), count, unsigned(hr));
    return pso;
}

ComPtr<ID3D12PipelineState> make_blit_pso(DXGI_FORMAT format) { return make_gfx_pso(g_blobs.blit_ps.Get(), &format, 1); }

// Puts together what Latewarp moves of a picture DLSS Frame Generation made (`format`) and its HUD layer.
ComPtr<ID3D12PipelineState> make_compose_pso(DXGI_FORMAT format) {
    const DXGI_FORMAT formats[2] = {format, kWarpFormat};
    return make_gfx_pso(g_blobs.compose_ps.Get(), formats, 2);
}

// The format can be a render target (textures that record_compose writes).
bool can_render(DXGI_FORMAT f) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT s{};
    s.Format = f;
    return g_dev.dev && SUCCEEDED(g_dev.dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof(s))) &&
           (s.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) != 0;
}

bool ensure_blit_pso(DXGI_FORMAT format) {
    if (g_dev.pso_blit && g_dev.blit_format == format) return true;
    if (!wait_idle()) return false;
    g_dev.pso_blit = make_blit_pso(format);
    g_dev.blit_format = g_dev.pso_blit ? format : DXGI_FORMAT_UNKNOWN;
    return g_dev.pso_blit != nullptr;
}

// Textures that depend on the back buffer size and format (present thread).
bool ensure_frame(uint32_t w, uint32_t h, DXGI_FORMAT format) {
    Frame& f = g_frame;
    if (f.bb_copy && f.w == w && f.h == h && f.format == format) return true;
    if (!wait_idle()) return false;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    std::lock_guard<std::mutex> sets_lock(g_sets_mutex);
    bury(std::move(f.hud[0]));  // game command lists may still copy into these
    bury(std::move(f.hud[1]));
    for (auto& e : g_fg_hud) e.time = 0;
    f = Frame{};  // (the presenter holds references to what its frames in flight read)
    for (Slot& s : g_dev.slots) s.probe_qpc = 0;
    g_hud_latest = -1;
    g_pub.latest = g_pub.reading = -1;
    ++g_pub.generation;
    const DXGI_FORMAT typed = typed_format(format);
    f.bb_copy = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp frame copy");
    f.hud[0] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp HUD-less 0");
    f.hud[1] = make_texture(w, h, typed, D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp HUD-less 1");
    if (!f.bb_copy || !f.hud[0] || !f.hud[1]) {
        f = Frame{};
        return false;
    }
    f.w = w;
    f.h = h;
    f.format = format;
    logf(Log::info, "frame textures created: %ux%u, back buffer format %d", w, h, int(format));
    return true;
}

// Allocated only when frame generation is used. A failed allocation falls back to whole-picture warp.
bool ensure_fg_snapshots() {
    Frame& f = g_frame;
    if (!f.fg_color) f.fg_color = make_texture(f.w, f.h, typed_format(f.format), D3D12_RESOURCE_FLAG_NONE, kNpsr, L"Reflex2Warp FG scene");
    if (!f.last_ui) f.last_ui = make_texture(f.w, f.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kAllSrv, L"Reflex2Warp FG HUD mask");
    if (!f.mask_count) f.mask_count = make_buffer(kStatsBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                 D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp FG mask size");
    return f.fg_color && f.last_ui && f.mask_count;
}

// The textures of the warp in the game's frames.
bool ensure_inband_textures() {
    Frame& f = g_frame;
    if (f.ui && f.out && f.mask && f.depth && f.gen) return true;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    f.ui = make_texture(f.w, f.h, kWarpFormat, uav | rt, kAllSrv, L"Reflex2Warp UI layer");
    const DXGI_FORMAT typed = typed_format(f.format);
    f.gen = make_texture(f.w, f.h, typed, can_render(typed) ? rt : D3D12_RESOURCE_FLAG_NONE, kNpsr,
                         L"Reflex2Warp generated picture without the HUD");
    f.out = make_texture(f.w, f.h, kWarpFormat, uav, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"Reflex2Warp output");
    f.mask = make_texture(f.w, f.h, kMaskFormat, uav, kAllSrv, L"Reflex2Warp weapon mask");
    f.depth = make_texture(f.w, f.h, kWarpDepthFormat, uav, kNpsr, L"Reflex2Warp depth");
    return f.ui && f.out && f.mask && f.depth && f.gen;
}

// The sets handed to the presenter.
bool ensure_sets() {
    Frame& f = g_frame;
    if (f.sets[kSets - 1].color) return true;
    const auto uav = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const DXGI_FORMAT typed = typed_format(f.format);
    // (render targets too: record_compose writes the pictures DLSS Frame Generation made into them)
    const auto rt = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const D3D12_RESOURCE_FLAGS color_flags = can_render(typed) ? rt : D3D12_RESOURCE_FLAG_NONE;
    Set made[kSets];
    for (Set& s : made) {
        s.color = make_texture(f.w, f.h, typed, color_flags, kNpsr, L"Reflex2Warp captured frame");
        s.ui = make_texture(f.w, f.h, kWarpFormat, uav | rt, kAllSrv, L"Reflex2Warp captured UI layer");
        s.mask = make_texture(f.w, f.h, kMaskFormat, uav, kAllSrv, L"Reflex2Warp captured weapon mask");
        s.depth = make_texture(f.w, f.h, kWarpDepthFormat, uav, kNpsr, L"Reflex2Warp captured depth");
        if (!s.color || !s.ui || !s.mask || !s.depth) return false;
    }
    std::lock_guard<std::mutex> lock(g_sets_mutex);
    for (int i = 0; i < kSets; ++i) f.sets[i] = std::move(made[i]);
    g_pub.latest = g_pub.reading = -1;
    ++g_pub.generation;
    return true;
}

// Records a copy of subresource 0 of `src` (in `state`) into `dst`, restoring both states.
void record_copy(ID3D12GraphicsCommandList* list, ID3D12Resource* src, D3D12_RESOURCE_STATES state, ID3D12Resource* dst,
                 const D3D12_BOX* box = nullptr, D3D12_RESOURCE_STATES dst_state = kNpsr) {
    const bool was_own = t_own_commands;
    t_own_commands = true;
    const bool readable = (state & D3D12_RESOURCE_STATE_COPY_SOURCE) != 0;
    D3D12_RESOURCE_BARRIER b[2];
    UINT n = 0;
    if (!readable) b[n++] = transition(src, state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    b[n++] = transition(dst, dst_state, D3D12_RESOURCE_STATE_COPY_DEST);
    // A depth/stencil source can have a different state on its stencil plane.
    for (UINT i = 0; i < n; ++i) b[i].Transition.Subresource = 0;
    list->ResourceBarrier(n, b);
    D3D12_TEXTURE_COPY_LOCATION d{};
    d.pResource = dst;
    d.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    d.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION s{};
    s.pResource = src;
    s.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    s.SubresourceIndex = 0;
    list->CopyTextureRegion(&d, 0, 0, 0, &s, box);
    for (UINT i = 0; i < n; ++i) std::swap(b[i].Transition.StateBefore, b[i].Transition.StateAfter);
    list->ResourceBarrier(n, b);
    t_own_commands = was_own;
}

// How a HUD-less texture maps onto the frame: all of it when it has the frame's size, else the area the game
// tagged when that has the frame's size (games may keep a texture larger than the screen, the picture in a part
// of it). The same format family and one sample. Its first subresource is copied. g_hud_mutex held.
struct HudCopy {
    bool ok = false;
    bool use_box = false;
    D3D12_BOX box{};
};
HudCopy hud_copy(ID3D12Resource* src, const uint32_t* extent) {
    HudCopy c;
    const D3D12_RESOURCE_DESC d = src->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.SampleDesc.Count != 1 || format_family(d.Format) != format_family(g_frame.format))
        return c;
    if (d.Width == g_frame.w && d.Height == g_frame.h) {
        c.ok = true;
        return c;
    }
    if (extent && extent[2] == g_frame.w && extent[3] == g_frame.h && uint64_t(extent[1]) + extent[2] <= d.Width &&
        uint64_t(extent[0]) + extent[3] <= d.Height) {
        c.ok = c.use_box = true;
        c.box = D3D12_BOX{extent[1], extent[0], 0, extent[1] + extent[2], extent[0] + extent[3], 1};
    }
    return c;
}

void note_ngx_list(ID3D12GraphicsCommandList* list) {
    if (!list) return;
    ComPtr<ID3D12Device> d;
    if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || !d) return;
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    if (g_ngx_device.Get() == d.Get()) return;
    if (g_ngx_device) g_reset_requested = true;  // the game made a new device
    g_ngx_device = d;
}

// ----------------------------------------------------------------------------------------------------
// Per-frame decisions
// ----------------------------------------------------------------------------------------------------

bool is_foreground() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

bool cursor_visible() {
    CURSORINFO ci{};
    ci.cbSize = sizeof(ci);
    return GetCursorInfo(&ci) && (ci.flags & CURSOR_SHOWING) && ci.hCursor != nullptr;
}

bool key_pressed(int vk, bool& was_down) {
    if (vk <= 0 || vk > 255) return false;
    const bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    const bool pressed = down && !was_down;
    was_down = down;
    return pressed;
}

// From chasmlol/reflex2-framewarp-reshade (MIT), framewarp.cpp:2608-2611,6373-6378,6434-6449.
DWORD WINAPI ahead_beep(void* value) {
    Beep(DWORD(uintptr_t(value)), 90);
    return 0;
}

void handle_keys() {
    static bool more = false, less = false;
    const int step = int(key_pressed(g_settings.ahead_more, more)) - int(key_pressed(g_settings.ahead_less, less));
    if (step) {
        float& share = g_settings.draw_ahead;
        share = std::clamp(std::round(share * 10) + float(step), 0.0f, 20.0f) / 10;
        save_settings();
        logf(Log::info, "Draw ahead %.2f", share);
        if (HANDLE thread = CreateThread(nullptr, 0, ahead_beep, reinterpret_cast<void*>(uintptr_t(600 + 400 * share)), 0, nullptr))
            CloseHandle(thread);
    }
    static bool toggle_down = false, calibrate_down = false;
    if (key_pressed(g_settings.toggle_key, toggle_down)) {
        g_settings.enabled = !g_settings.enabled;
        save_settings();
        logf(Log::info, "Frame Warp %s", g_settings.enabled ? "on" : "off");
    }
    if (key_pressed(g_settings.calibrate_key, calibrate_down)) g_warp.toggle_calibration();
}

const char* skip_reason(bool foreground) {
    const bool testing = g_settings.test_yaw != 0.0f;
    if (!g_settings.enabled) return "off (press the toggle key, F8 by default)";
    if (g_calibrating) return "paused while calibrating";
    if (!testing && !foreground) return "paused: the game is not the foreground window";
    if (!testing && g_settings.skip_when_cursor && cursor_visible()) return "paused: mouse cursor visible (menu or ReShade overlay)";
    if (g_fg.on && !g_settings.fg_support) return "paused: DLSS Frame Generation is on (warping with it is off under Advanced)";
    if (g_settings.skip_when_no_dlss && ms_since(hooks::g_info.dlss_qpc.load()) > 250.0) return "paused: no DLSS in this frame";
    if (!testing && !g_input.alive()) return "paused: mouse helper (reflex2warp_input.exe) is not running";
    return nullptr;
}

void publish(WarpStatus& st, uint64_t frame) {
    st.presents = frame;
    st.proxy_device = g_dev.proxy;
    st.latewarp_dll_loaded = g_latewarp_dll;
    std::snprintf(st.latewarp, sizeof(st.latewarp), "%s", g_lw.status);
    st.hud_coverage = g_last_coverage;
    st.hud_trusted = g_fg.on ? g_last_coverage <= g_settings.hud_max_coverage : frame >= g_hud_untrusted_until;
    st.big_ui = frame < g_big_ui_until;
    st.calibrating = g_calibrating;
    st.fg_on = g_fg.on;
    st.fg_steady = g_fg.cadence.size >= 2 && g_fg.cadence.place < g_fg.cadence.size;
    st.fg_size = g_fg.cadence.size;
    st.fg_stats = g_fg.window.last;
    if (g_calibrating) {
        int64_t x, y;
        g_input.read(x, y);
        st.calibration_counts = x - g_calib_x0;
    }
    std::snprintf(st.calibration_result, sizeof(st.calibration_result), "%s", g_calib_result);
    st.overlay_mode = g_overlay_mode;
    st.rtss_fallback = g_rtss_fallback.load();
    st.overlay_shown = g_pres_shown.load();
    st.game_fps = g_game_fps;
    st.picture_fps = g_picture_fps;
    st.presented_fps = g_pres_fps.load();
    st.presented = g_pres_presented.load();
    st.late_share = g_pres_late.load();
    st.shown_fps = g_pres_new_fps.load();
    st.gpu_wait_ms = g_pres_gpu_wait.load();
    st.gpu_wait_hi_ms = g_pres_gpu_wait_hi.load();
    st.gpu_work_ms = g_pres_gpu_work.load();
    st.queued_frames = g_pres_queued.load();
    st.turn_source = g_turn_source.load();
    if (g_overlay_mode && st.warping && !g_fg.on)
        st.movement_warped = !st.relative_depth && st.depth_source != DepthSource::none && movement_warped();
    st.show_delay_ms = float(qpc_ms(g_show_delay.load()));
    {
        std::lock_guard<std::mutex> lock(g_pres_status_mutex);
        std::memcpy(st.overlay, g_pres_status, sizeof(st.overlay));
        std::memcpy(st.queue, g_pres_queue, sizeof(st.queue));
    }
    std::lock_guard<std::mutex> lock(g_status_mutex);
    g_status = st;
}

// Hides the overlay (own presentation) until the next captured frame.
void hide_overlay(const char* reason) {
    std::lock_guard<std::mutex> lock(g_sets_mutex);
    g_pub.wanted_until = 0;
    g_pub.discard_through = g_pub.seq;
    std::snprintf(g_pub.hide_reason, sizeof(g_pub.hide_reason), "%s", reason);
}

// ----------------------------------------------------------------------------------------------------
// Game-side recording (present thread): the finished frame, its HUD-less picture, HUD layer and mask
// ----------------------------------------------------------------------------------------------------

struct Prep {
    uint64_t frame = 0;
    ID3D12Resource* bb = nullptr;
    uint32_t w = 0, h = 0;
    Slot* slot = nullptr;
    int slot_index = -1;
    UINT base = 0;
    ID3D12GraphicsCommandList* L = nullptr;
    ID3D12Resource* hudless = nullptr;
    HudSource hud_source = HudSource::none;
    ComPtr<ID3D12Resource> sl_res;  // the Streamline HUD-less tag, copied at present
    int64_t fg_input_time = 0;
    uint32_t fg_input_index = 0;
    bool fg_input_matched = false, fg_input_paired = false;
    ComPtr<ID3D12Resource> hud_draw;  // rendered picture with UI, before interpolation
    int64_t scene_tag = 0;
    D3D12_RESOURCE_STATES sl_state = D3D12_RESOURCE_STATE_COMMON;
    bool sl_has_index = false, sl_stale = false;
    uint32_t sl_index = 0;
    HudCopy sl_copy;                // which part of it
    bool hud_measured = false, hud_used = false, masked = false;
    bool blend_ui = false;
    bool character_mask = false, character_motion = false;
    bool depth_pivot = false;
    TagEntry sl_ui;
    DXGI_FORMAT ui_format = DXGI_FORMAT_UNKNOWN;
    bool alpha_only = false;
    ComPtr<ID3D12Resource> depth_tex;  // DLSS depth copy (the game's depth values, top-left depth_w x depth_h)
    ComPtr<ID3D12Resource> flow, vectors;
    bool relative_depth = false;
    int64_t picture_period = 0, depth_time = 0, depth_shot = 0;
    uint32_t depth_w = 0, depth_h = 0;
    bool depth_inverted = true;
    TagEntry sl_depth;                 // the Streamline depth tag of this frame
    bool fg_depth_cached = false;      // frame generation: the warp's depth comes from the snapshot (g_frame.fg_depth)
    bool fg_depth_bridge = false;      // an interpolated picture still waiting for its second endpoint
    bool unmatched_snapshot() const { return fg_depth_cached && depth_match != 2 && !fg_depth_bridge; }
    int64_t paired_eval = 0;           // DLSS evaluation of this exact FG group
    bool by_index = false;             // the presented frame's Streamline index is known (Reflex marker)
    uint32_t present_index = 0;
    int hud_match = 0, depth_match = 0, cam_match = 0;  // 2: the presented frame's own, 1: the newest, 0: none
    camera::FrameCam cam;              // the game's camera of this frame (cam_match > 0)
    bool grouped_camera = false;       // same direct DLSS evaluation as the first picture of this FG group
    float orbit = 0.0f, near_o = 0.1f, far_o = 1000.0f;
    DepthSource depth_source = DepthSource::none;
    bool generated = false;  // a picture DLSS Frame Generation made (see FgState)
    float fg_t = 1.0f;       // where it lies from the frame before (0) to its own (1)
};

bool current_direct_camera(const Prep& p) {
    return p.cam.ngx && p.cam.qpc && (p.cam.present == p.frame || p.grouped_camera);
}

void pick_camera(Prep& p) {
    p.cam_match = camera::find(p.by_index, p.present_index, p.cam, p.frame);
    if (!g_fg.on || !p.by_index || p.cam_match == 2) return;
    if (g_fg.direct_camera.valid && p.present_index == g_fg.index && p.frame >= g_fg.direct_camera.present &&
        p.frame - g_fg.direct_camera.present < 8 && ms_since(g_fg.direct_camera.qpc) < 100.0) {
        p.cam = g_fg.direct_camera;
        p.cam_match = 1;
        p.grouped_camera = true;
    } else if (current_direct_camera(p) && g_fg.cadence.place == 0) {
        g_fg.direct_camera = p.cam;
    }
}

// ReShade.log, every 10 s while presented frames miss their own Streamline camera (and once at the start): a game
// whose frame tokens and present markers disagree, or whose constants stop arriving, leaves its camera unused
// between frames (gamepad turns are then not followed). Without Frame Generation, which shares cameras by design.
void note_camera_pairing(const Prep& p) {
    if (g_fg.on || !p.by_index || !hooks::g_info.sl_frame_tokens.load() || p.cam.ngx) return;
    static uint32_t frames = 0, own = 0, older = 0, newer = 0, untokened = 0, none = 0;
    static int32_t gap = 0;  // presented minus camera frame index, last seen
    static int64_t since = 0;
    static bool reported = false;
    if (!since) since = qpc_now();
    ++frames;
    if (p.cam_match == 2) {
        ++own;
    } else if (!p.cam_match) {
        ++none;
    } else if (!p.cam.has_index) {
        ++untokened;
    } else {
        gap = int32_t(p.present_index - p.cam.index);
        ++(gap > 0 ? older : newer);
    }
    const double ms = ms_since(since);
    if (ms < 10000.0) return;
    if (!reported || own < frames)
        logf(Log::info,
             "camera pairing (%.0f s): %u of %u presented frames had their own Streamline camera; the newest camera instead: %u older, "
             "%u newer (last gap %+d: the presented frame's index minus the camera's), %u without a frame token; no camera: %u; constants of other "
             "viewports ignored so far: %llu",
             ms / 1000.0, own, frames, older, newer, gap, untokened, none,
             static_cast<unsigned long long>(hooks::g_info.sl_other_viewport_constants.load()));
    reported = true;
    frames = own = older = newer = untokened = none = 0;
    gap = 0;
    since = qpc_now();
}

bool matches_relative_depth(const Prep& p, const DepthEntry& e) {
    if (!e.tex || !e.eval_qpc || e.camera_qpc || e.frame != p.frame || !e.w || !e.h || !p.w || !p.h) return false;
    const int64_t age = qpc_now() - e.eval_qpc;
    return age >= 0 && age <= qpc_freq() / 10 &&
           std::fabs(double(e.w) * p.h / (double(e.h) * p.w) - 1.0) <= 0.05;
}

// Called under g_depth_mutex. A newer evaluation can already be recorded before a
// present. Direct hosts have no Streamline token, so use the shared evaluation stamp.
// With frame generation and Reflex markers, every picture of group N shows game frame N: its depth is the
// evaluation recorded after frame N-1's PRESENT_START. A group of 4-8 pictures outlasts the next frame's
// evaluation, so `paired` keeps it for the whole group instead of the two presents after it.
int depth_copy_for(const Prep& p, bool* paired = nullptr) {
    if (paired) *paired = false;
    if (!p.cam_match && !p.cam.ngx && !g_fg.on) {
        // Capture can run after the next evaluation was recorded. Match the
        // local present number, never a future frame's depth or vectors.
        int best = -1;
        for (int i = 0; i < kDepthEntries; ++i) {
            const auto& e = g_depth[i];
            if (!matches_relative_depth(p, e)) continue;
            if (best < 0 || e.w > g_depth[best].w || (e.w == g_depth[best].w && e.eval_qpc > g_depth[best].eval_qpc)) best = i;
        }
        if (best >= 0 || !g_settings.weapon_mask) return best;
    }
    if (!p.cam.ngx) {
        if (!g_fg.on || !p.by_index) return g_depth_latest;
        const int64_t now = qpc_now();
        int best = -1;
        for (int i = 0; i < kDepthEntries; ++i) {
            const auto& e = g_depth[i];
            if (e.frame == ~0ull || !e.has_after || e.after_present + 1 != p.present_index ||
                e.eval_qpc > now || now - e.eval_qpc > qpc_freq() / 10) continue;
            // More than one after the same present: the main view, then the first (a game that records ahead
            // can evaluate the next frame before it presents this one).
            if (best < 0 || e.w > g_depth[best].w || (e.w == g_depth[best].w && e.eval_qpc < g_depth[best].eval_qpc)) best = i;
        }
        // A newer evaluation may already belong to a different game frame,
        // even if it was recorded only a single present ago.
        if (best < 0) return -1;
        if (paired) *paired = true;
        return best;
    }
    if (!current_direct_camera(p)) return -1;
    for (int i = 0; i < kDepthEntries; ++i)
        if (g_depth[i].camera_qpc == p.cam.qpc && g_depth[i].frame == p.cam.present) return i;
    return -1;
}

// A depth copy belongs to this picture: the evaluation of its own game frame (a direct camera's, or the FG
// group's, see depth_copy_for), else one from within the last two presents.
bool depth_current(const Prep& p, const DepthEntry& e, bool paired) {
    return e.frame != ~0ull && (p.grouped_camera || paired || e.frame + 2 >= p.frame);
}

// Super Resolution can supply a perfectly usable depth image without any camera
// matrices. For a perspective projection with a distant far plane, the ratio of
// subject to background depth does not depend on the unknown near plane. Use
// one consistent scale for both orbit and reprojection. Never publish a fake pose.
void prepare_relative_depth(Prep& p, Frame& f, const DepthEntry& e) {
    if (g_fg.on || p.cam_match || p.cam.ngx || !g_settings.use_depth || !p.depth_tex || !matches_relative_depth(p, e)) return;
    const int64_t dt = e.eval_qpc - f.relative_time;
    const uint64_t frames = p.frame - f.relative_frame;
    const bool same = f.relative_shot && !e.reset && e.inverted == f.relative_inverted && frames >= 1 && frames <= 3 &&
                      dt > 0 && dt <= qpc_freq() / 10;
    if (!same) {
        f.relative_shot = e.eval_qpc;
        f.depth_pivot = {};
    }
    f.relative_frame = p.frame;
    f.relative_time = e.eval_qpc;
    f.relative_inverted = e.inverted;
    p.depth_time = e.eval_qpc;
    p.depth_shot = f.relative_shot;
    p.relative_depth = true;
    if (same && e.has_flow && g_overlay_mode && g_settings.follow_game_camera) p.flow = e.flow;
    const float fps = g_game_fps.load();
    const int64_t nominal = fps > 5.0f ? int64_t(qpc_freq() / double(fps)) : 0;
    const int64_t measured = same ? dt / int64_t(frames) : qpc_freq() / 60;
    p.picture_period = std::clamp<int64_t>(nominal ? nominal : measured, qpc_freq() / 500, qpc_freq() / 10);
}

// 2: the tag of the presented frame (by frame index), 1: the newest recent one, 0: none. With `stale_ok`, else
// the newest one however old (out.stale): games may tag a texture once and keep drawing into it.
// (Without frame generation; see pick_fg_tag.)
int pick_tag(const TagRing& ring, uint64_t frame, bool by_index, uint32_t index, TagEntry& out, bool stale_ok = false) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int newest = -1, any = -1;
    for (int k = 0; k < kTagRing; ++k) {
        const int i = (ring.next + kTagRing - 1 - k) % kTagRing;  // newest first
        const TagEntry& e = ring.e[i];
        if (!e.res) continue;
        if (any < 0) any = i;
        if (e.present + 2 < frame) continue;
        if (by_index && e.has_index && e.index == index) {
            out = e;
            out.stale = false;
            return 2;
        }
        if (newest < 0) newest = i;
    }
    if (newest < 0 && stale_ok) newest = any;
    if (newest < 0) return 0;
    out = ring.e[newest];
    out.stale = newest == any && ring.e[newest].present + 2 < frame;
    return 1;
}

// With frame generation only the tag of the group's own game frame (by its index) is read, at the group's first
// picture: later the game may draw the next frame into the same texture. The game may also tag a frame a little after
// its Reflex present marker, so the next pictures (up to kFgLatePlaces) may still take it while no newer frame is
// tagged. A private snapshot has no such restriction. A legacy tag may only be read on the first picture,
// from the exact camera's batch. A real token takes precedence even if the legacy tag arrived later.
enum class FgTag { found, late, too_late, not_yet, newer_only, none };
FgTag pick_fg_tag(TagRing& ring, const Prep& p, uint32_t place, TagEntry& out, int64_t scene_tag = 0) {
    const uint32_t index = p.present_index;
    const uint64_t batch = p.by_index && p.cam_match == 2 && p.cam.has_index && p.cam.index == index &&
                           !p.cam.ngx && p.cam.orientation_ok && !place ? p.cam.tag_batch : 0;
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    int match = -1, legacy = -1;
    bool newer = false, older = false;
    const double lifetime = (&ring == &g_tags_hudless || &ring == &g_tags_draw) ? kDifferenceLifetimeMs : 1000.0;
    for (int k = 0; k < kTagRing + kSlots; ++k) {
        const TagEntry& e = ring.e[k];
        if (!e.res || (scene_tag && e.scene_tag != scene_tag)) continue;
        if (!e.has_index) {
            if (batch && e.tag_batch == batch && !e.snapshot && e.state != D3D12_RESOURCE_STATES(~0u) &&
                ms_since(e.qpc) <= kDifferenceLifetimeMs && (legacy < 0 || e.qpc > ring.e[legacy].qpc)) legacy = k;
            continue;
        }
        if (ms_since(e.qpc) > lifetime) continue;
        const int32_t d = int32_t(e.index - index);
        if (d == 0) {
            if (match < 0 || e.qpc > ring.e[match].qpc) match = k;  // (tagged again: the newest)
        } else if (d > 0) {
            newer = true;
        } else {
            older = true;
        }
    }
    if (match < 0 && legacy >= 0) {
        out = ring.e[legacy];
        out.index = index;
        return FgTag::found;
    }
    if (match >= 0) {
        auto& e = ring.e[match];
        if (!e.snapshot && place != 0 && (place > kFgLatePlaces || newer)) return FgTag::too_late;
        if (e.snapshot) e.read_until = g_dev.fence_next + 1;
        out = e;
        out.stale = false;
        return place == 0 ? FgTag::found : FgTag::late;
    }
    return newer ? FgTag::newer_only : older ? FgTag::not_yet : FgTag::none;
}

void count_fg_tag(FgTag got, uint32_t place) {
    if (got == FgTag::late) ++g_fg.tag_late;
    if (place != 0) return;
    if (got == FgTag::found) ++g_fg.tag_first;
    else if (got == FgTag::not_yet) ++g_fg.tag_not_yet;
    else if (got == FgTag::newer_only) ++g_fg.tag_newer;
}

DXGI_FORMAT ui_view(DXGI_FORMAT fmt, bool alpha_only) {
    if (alpha_only) {
        if (fmt == DXGI_FORMAT_R8_TYPELESS) fmt = DXGI_FORMAT_R8_UNORM;
        if (fmt != DXGI_FORMAT_R8_UNORM && fmt != DXGI_FORMAT_R16_UNORM &&
            fmt != DXGI_FORMAT_R16_FLOAT && fmt != DXGI_FORMAT_R32_FLOAT) return DXGI_FORMAT_UNKNOWN;
    } else {
        if (fmt == DXGI_FORMAT_R8G8B8A8_TYPELESS || fmt == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
            fmt == DXGI_FORMAT_R10G10B10A2_TYPELESS || fmt == DXGI_FORMAT_R16G16B16A16_TYPELESS) fmt = typed_format(fmt);
        if (fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB && fmt != DXGI_FORMAT_B8G8R8A8_UNORM &&
            fmt != DXGI_FORMAT_B8G8R8A8_UNORM_SRGB && fmt != DXGI_FORMAT_R10G10B10A2_UNORM && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)
            return DXGI_FORMAT_UNKNOWN;
    }
    return fmt;
}

// Use the tagged alpha channel as coverage only. The finished picture supplies
// the UI colour in the swap chain's encoding, including any post-processing.
bool pick_ui(Prep& p, TagRing& ring, bool alpha_only) {
    TagEntry tag;
    if (g_fg.on) {
        const FgTag got = pick_fg_tag(ring, p, g_fg.cadence.place, tag);
        if (got != FgTag::found && got != FgTag::late) return false;
    } else if (pick_tag(ring, p.frame, p.by_index, p.present_index, tag) != 2) return false;
    const D3D12_RESOURCE_DESC d = tag.res->GetDesc();
    const auto fmt = ui_view(d.Format, alpha_only);
    if (fmt == DXGI_FORMAT_UNKNOWN || d.Width != p.w || d.Height != p.h || d.SampleDesc.Count != 1 || d.DepthOrArraySize != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || tag.state == D3D12_RESOURCE_STATES(~0u) || !(tag.state & kNpsr) ||
        tag.extent[0] || tag.extent[1] || (tag.extent[2] && tag.extent[2] != p.w) || (tag.extent[3] && tag.extent[3] != p.h))
        return false;
    p.sl_ui = tag;
    p.ui_format = fmt;
    p.alpha_only = alpha_only;
    return true;
}

// While the GPU is frames behind the game, the newest finished input can be two frames old. The HUD hardly moves in
// that time; without a mask it would turn with the scene in every other picture.
bool recent_fg_input(const Prep& p, int64_t time, uint32_t index, bool matched) {
    const uint32_t age = p.present_index - index;
    return time && p.by_index && age <= kFgReuse && (!p.cam.reset || (matched && age == 0)) &&
           ms_since(time) <= 100.0;
}

void pick_fg_input(Prep& p) {
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    FgHudEntry* best = nullptr;
    bool early = false;
    for (int i = 0; i < kFgHudSlots; ++i) {
        auto& e = g_fg_hud[i];
        if (!recent_fg_input(p, e.time, e.index, e.matched) || (g_frame.color_ok && e.time <= g_frame.fg_input_time)) continue;
        const bool written = copy_written(kDepthEntries + i, e.ticket);
        if (!written && !(e.matched && ordered_copy(e.ticket, e.index, p.present_index, g_fg.exact))) continue;
        if (!best || e.time > best->time) {
            best = &e;
            early = !written;
        }
    }
    if (!best) return;
    g_fg.early_hud += early;
    best->read_until = g_dev.fence_next + 1;
    p.sl_res = best->scene;
    p.sl_copy.ok = true;
    p.sl_state = kNpsr;
    p.sl_ui.res = best->layer;
    p.sl_ui.state = kNpsr;
    p.ui_format = kFgLayerFormat;
    p.alpha_only = false;  // the snapshot always packs coverage into .a
    p.fg_input_paired = best->paired;
    p.fg_input_time = best->time;
    p.fg_input_index = best->index;
    p.fg_input_matched = best->matched;
}

// ReShade.log: which HUD-less picture keeps the HUD in place, or why none does (a few times, not every frame).
// verdict: 0 kept in place, 1 a large UI on screen (Frame Warp pauses), 2 not used (the HUD is warped).
void log_hud_measurement(HudSource source, float coverage, int verdict, uint64_t frame) {
    static HudSource last_source = HudSource::none;
    static int last_verdict = 0;
    static int64_t last_log = 0;
    static int logs = 0;
    if (source == last_source && verdict == last_verdict) return;
    if (logs >= 40 || (logs >= 6 && ms_since(last_log) < 10000.0)) return;
    last_source = source;
    last_verdict = verdict;
    last_log = qpc_now();
    ++logs;
    if (verdict == 0)
        logf(Log::info, "HUD: kept in place with the HUD-less picture from %s (%.1f%% of the screen counted as HUD, frame %llu)",
             hud_source_name(source), coverage * 100.0f, static_cast<unsigned long long>(frame));
    else if (verdict == 1)
        logf(Log::info,
             "HUD: %.1f%% of the screen differs from the HUD-less picture from %s (limit %.0f%%), which has kept the HUD in place "
             "before: a menu or another large UI, Frame Warp pauses (frame %llu)",
             coverage * 100.0f, hud_source_name(source), g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
    else
        logf(Log::info,
             "HUD: the HUD-less picture from %s differs from the finished frame in %.1f%% of the screen (limit %.0f%%): not used, the HUD "
             "is warped with the picture (frame %llu)",
             hud_source_name(source), coverage * 100.0f, g_settings.hud_max_coverage * 100.0f, static_cast<unsigned long long>(frame));
}

void store_tag(TagRing& ring, const SlTag& t) {
    std::lock_guard<std::mutex> lock(g_tags_mutex);
    TagEntry& e = ring.e[ring.next];
    ring.next = (ring.next + 1) % kTagRing;
    e = {};
    e.res = t.resource;
    e.state = D3D12_RESOURCE_STATES(t.state);
    std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.has_index = t.has_index;
    e.index = t.index;
    e.tag_batch = t.tag_batch;
    e.present = g_presents.load();
    e.qpc = qpc_now();
}

bool saving_fg_tags() {
    return g_settings.fg_support && ms_since(hooks::g_info.fg_qpc.load()) < 1000.0;
}

// A volatile tag can be overwritten as soon as the tagging call returns.
// Copy only plane zero while it is valid. No dispatch or descriptor changes
// on the game's list. The group's first present converts this into its own snapshot.
bool snapshot_fg_tag(TagRing& ring, const SlTag& t, int64_t scene_tag = 0) {
    // Both colour snapshots may already be copy sources without being compute shader inputs.
    const bool color = t.type == 2;
    if (!t.has_index || !t.list || !saving_fg_tags() ||
        t.state == ~0u || (!color && !(t.state & kNpsr)) || t.list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load() || g_dev.removed.load()) return false;
    ComPtr<ID3D12Device> dev;
    if (FAILED(t.list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native)) return false;
    const auto d = t.resource->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        d.MipLevels != 1 || uint64_t(t.extent[1]) + t.extent[2] > d.Width || uint64_t(t.extent[0]) + t.extent[3] > d.Height)
        return false;
    auto format = d.Format;
    uint32_t width = uint32_t(d.Width), height = d.Height;
    HudCopy copy;
    if (color) {
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        if (!g_frame.bb_copy) return false;
        copy = hud_copy(t.resource, t.extent);
        if (!copy.ok) return false;
        width = g_frame.w;
        height = g_frame.h;
        format = typed_format(g_frame.format);
    } else if (t.type == 0) {
        if (depth_srv_format(format) == DXGI_FORMAT_UNKNOWN) return false;
        if (format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT) format = DXGI_FORMAT_R32G8X24_TYPELESS;
        if (format == DXGI_FORMAT_D24_UNORM_S8_UINT) format = DXGI_FORMAT_R24G8_TYPELESS;
        if (format == DXGI_FORMAT_D32_FLOAT) format = DXGI_FORMAT_R32_TYPELESS;
        if (format == DXGI_FORMAT_D16_UNORM) format = DXGI_FORMAT_R16_TYPELESS;
    } else if ((format != DXGI_FORMAT_R16G16_FLOAT && format != DXGI_FORMAT_R32G32_FLOAT) ||
               t.extent[0] || t.extent[1]) return false;

    std::lock_guard<std::mutex> lock(g_tags_mutex);
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    TagEntry *slot = nullptr, *empty = nullptr;
    for (int k = kTagRing; k < kTagRing + kSlots; ++k) {
        auto& e = ring.e[k];
        if (!e.res) {
            if (!empty) empty = &e;
            continue;
        }
        // Repeated tags for a token share a slot, even when several are issued
        // before Present. Once selected, the group's source stays immutable.
        if (e.has_index && e.index == t.index && ms_since(e.qpc) < kDifferenceLifetimeMs) {
            if (e.scene_tag == scene_tag) {
                if (e.read_until) return true;
                slot = &e;
                break;
            }
            // A re-tagged scene supersedes its earlier unconsumed draw. A late
            // callback for the old tag must not displace the newer pair.
            if (scene_tag && e.scene_tag < scene_tag && !e.read_until) {
                slot = &e;
                break;
            }
        }
        if (e.read_until > done) continue;
        // After the capture, later presents use the group's own scene and mask.
        // Reuse completed full-resolution allocations before growing either ring.
        const bool consumed = color && e.read_until && int32_t(t.index - e.index) > 0;
        if (!consumed && e.has_index && int32_t(t.index - e.index) < 3 && ms_since(e.qpc) < kDifferenceLifetimeMs) continue;
        if (!slot || e.qpc < slot->qpc) slot = &e;
    }
    if (empty && (!slot || (!color && slot->index != t.index))) slot = empty;
    if (!slot) return false;
    auto& e = *slot;
    if (e.snapshot) {
        const auto old = e.res->GetDesc();
        if (old.Width != width || old.Height != height || old.Format != format) bury(std::move(e.res));
    } else e = {};
    if (!e.res) {
        e.res = make_texture(width, height, format, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                     scene_tag ? L"Reflex2Warp picture before interpolation" : color ? L"Reflex2Warp tagged scene" :
                                     t.type == 0 ? L"Reflex2Warp tagged depth" : L"Reflex2Warp tagged motion");
        if (!e.res) { e = {}; return false; }
    }
    record_copy(t.list, t.resource, D3D12_RESOURCE_STATES(t.state), e.res.Get(), copy.use_box ? &copy.box : nullptr);
    e.state = kNpsr;
    if (color) std::fill_n(e.extent, 4, 0u);  // the snapshot already contains only the tagged display area
    else std::memcpy(e.extent, t.extent, sizeof(e.extent));
    e.snapshot = e.has_index = true;
    e.index = t.index;
    e.present = g_presents.load();
    e.qpc = qpc_now();
    e.scene_tag = scene_tag;
    e.read_until = 0;
    if (&ring == &g_tags_hudless && g_settings.hud_patterns)
        t_hud_draw = {e.qpc, t.index};
    return true;
}

// How far in front of the camera it turns around (0: around itself).
float chosen_pivot() {
    switch (pivot_mode(g_settings)) {
        case 0: return camera::pivot_estimate();
        case 2: return std::max(0.0f, g_settings.pivot_distance);
        default: return 0.0f;
    }
}

// The camera is a first-person one (it turns around itself).
bool first_person() {
    const int mode = pivot_mode(g_settings);
    if (mode == 1) return true;
    if (mode == 2) return g_settings.pivot_distance < kThirdPersonPivot;
    int samples = 0;
    const float d = camera::pivot_estimate(&samples);
    return samples >= 5 && d < kThirdPersonPivot;
}

// Consume completed depth probes in submission order, even when their command
// allocators will not be reused for another few frames. Never wait for a probe.
void read_depth_probes(int oldest, uint64_t done) {
    auto& pivot = g_frame.depth_pivot;
    for (int i = 0; i < kSlots; ++i) {
        Slot& s = g_dev.slots[(oldest + i) % kSlots];
        if (!s.probe_qpc || !s.fence_value || s.fence_value > done) continue;
        void* ptr = nullptr;
        D3D12_RANGE range{4, kStatsBytes};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const float tracked = pivot.tracked(s.probe_shot, s.probe_qpc);
            const float z = subject_distance(static_cast<const float*>(ptr) + 1, s.probe_near, s.probe_far, tracked, s.probe_shoulders);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            pivot.observe(s.probe_shot, s.probe_qpc, z);
        }
        s.probe_qpc = 0;
    }
}

// A generated picture lies between two real poses. While the game's list for
// the second pose is pending, the first endpoint is usable on the present
// queue. Never borrow the next camera, or extend the snapshot's age/index.
// In first person the hands barely move on the screen between two frames: the
// rendered picture can use it as well, rather than dragging them with the scenery.
bool bridge_depth(const Frame& f, const Prep& p, const DepthEntry& pending) {
    const bool subject = first_person() || (p.generated && character_protection(g_settings) && f.character_ok);
    if (!subject || !p.by_index || p.depth_match || p.cam_match != 2 || p.cam.ngx || !p.cam.depth_ok ||
        !p.cam.has_index || p.cam.index != p.present_index || p.cam.reset || pending.reset ||
        !f.depth_ok || f.depth_source != DepthSource::dlss ||
        f.depth_index + 1 != p.present_index || !f.depth_eval || ms_since(f.depth_eval) > 100.0) return false;
    const auto& prev = f.depth_camera;
    if (!prev.has_index || prev.index != f.depth_index || prev.inverted != p.cam.inverted ||
        !(p.cam.vfov > 0 && std::fabs(prev.vfov - p.cam.vfov) < 0.02f && std::fabs(prev.aspect - p.cam.aspect) < 0.01f &&
          p.cam.near_dist > 0 && std::fabs(prev.near_dist - p.cam.near_dist) < 0.01f * p.cam.near_dist)) return false;
    const auto a = camera::pose_of(prev), b = camera::pose_of(p.cam);
    return a.pos_ok && b.pos_ok && b.t - a.t <= qpc_freq() / 10 && camera::continuous(a, b, p.orbit);
}

// Takes a free slot, resets its list and picks this frame's HUD-less picture, depth and camera.
bool begin_frame(Prep& p, WarpStatus& st) {
    const int slot_index = g_dev.next_slot;
    Slot& s = g_dev.slots[slot_index];
    if (!wait_fence(g_dev.fence.Get(), g_dev.fence_event, s.fence_value, 100)) {
        release_stale_fg_gates(qpc_now());
        std::snprintf(st.state, sizeof(st.state), "skipped a frame: GPU work has not completed");
        static int64_t last_timeout = 0;
        if (ms_since(last_timeout) > 1000.0) {
            last_timeout = qpc_now();
            logf(Log::warning, "present slot %d pending: fence %llu/%llu, device status 0x%08X", slot_index,
                 g_dev.fence->GetCompletedValue(), s.fence_value, unsigned(g_dev.native->GetDeviceRemovedReason()));
        }
        return false;
    }
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return false;
    g_dev.next_slot = (slot_index + 1) % kSlots;
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        finish_ahead(s);
        s.active = false;
        note_times(s, slot_index);
    }
    for (auto& r : s.held) r.Reset();
    read_depth_probes(slot_index, done);
    if (s.near_pending) {
        void* ptr = nullptr;
        D3D12_RANGE range{0, kProofBytes}, none{0, 0};
        if (SUCCEEDED(s.near_score->Map(0, &range, &ptr)) && ptr) {
            const auto* v = static_cast<const int32_t*>(ptr);
            g_fg.near_score = v[0];
            g_fg.near_held += v[1] + v[5];
            g_fg.near_scenery += v[2] + v[6];
            g_fg.near_own += v[3] + v[7];
            g_fg.near_travel += v[4] + v[8];
            s.near_score->Unmap(0, &none);
        }
        s.near_pending = false;
    }
    if (s.stats_pending) {
        void* ptr = nullptr;
        D3D12_RANGE range{0, 4};
        if (SUCCEEDED(s.readback->Map(0, &range, &ptr)) && ptr) {
            const uint32_t n = *static_cast<const uint32_t*>(ptr);
            D3D12_RANGE none{0, 0};
            s.readback->Unmap(0, &none);
            g_last_coverage = s.stats_pixels ? float(n) / float(s.stats_pixels) : 0.0f;
            const bool within = g_last_coverage <= g_settings.hud_max_coverage;
            if (g_fg.on) {
                if (!within) ++g_fg.rejected;
                if (s.stats_draw) {
                    if (!within) ++g_fg.rejected_draws;
                    if (!g_fg.logged_draw) {
                        logf(Log::info, "FG HUD: first paired draw before interpolation, frame %u, coverage %.2f%% (%s)",
                             s.stats_index, g_last_coverage * 100.0f, within ? "accepted" : "over limit");
                        g_fg.logged_draw = true;
                    }
                }
                if (s.stats_native && g_fg.by_index && g_fg.index - s.stats_index <= kSlots) {
                    g_fg.menu.observe(s.stats_index, !within);
                    g_big_ui_until = g_fg.menu.paused ? p.frame + 16 : 0;
                }
            } else {
                const int src = std::clamp(int(s.stats_source), 0, 3);
                if (within && g_last_coverage >= kRealHud) g_hud_proven[src] = true;
                int verdict = 0;
                if (within) {
                    g_big_ui_until = 0;
                } else if (g_hud_proven[src]) {
                    verdict = 1;
                    g_big_ui_until = p.frame + 8;
                } else {
                    verdict = 2;
                    g_hud_untrusted_until = p.frame + 60;
                }
                log_hud_measurement(s.stats_source, g_last_coverage, verdict, p.frame);
            }
        }
        s.stats_pending = false;
    }
    if (FAILED(s.allocator->Reset()) || FAILED(s.list->Reset(s.allocator.Get(), nullptr))) {
        std::snprintf(st.state, sizeof(st.state), "could not reset the command list");
        return false;
    }
    p.slot = &s;
    p.slot_index = slot_index;
    p.base = UINT(slot_index) * kSlotDescriptors;
    p.L = s.list.Get();
    p.generated = g_fg.cadence.generated();
    p.fg_t = g_fg.cadence.fraction();

    // The presented frame's Streamline index (its Reflex PRESENT_START marker), to find its own tags and camera:
    // a game that renders ahead of its present may already have tagged the next frame.
    p.by_index = g_fg.by_index;
    p.present_index = g_fg.index;
    pick_camera(p);
    note_camera_pairing(p);

    // This frame's HUD-less picture: the Streamline tag (valid until present: copied now), else a copy the
    // game's own command lists made before the HUD. A tag of this very frame wins; a copy made in this frame wins
    // over a tag from long ago (a game may tag its HUD-less texture once, see the log).
    Frame& f = g_frame;
    if (p.cam_match || p.cam.ngx || !g_settings.use_depth) f.relative_shot = 0;
    if (g_fg.on) {
        if (!p.by_index || !g_settings.hud_enable || !g_settings.hud_streamline ||
            (f.color_ok && (f.color_sdr != g_capture.sdr || ms_since(f.color_time) > kDifferenceLifetimeMs)) ||
            (f.fg_input_time && !recent_fg_input(p, f.fg_input_time, f.fg_input_index, f.fg_input_matched)))
            f.last_ui_ok = f.previous_ok = f.color_ok = false;
        else if (f.last_ui_ok && ms_since(f.mask_time) > kDifferenceLifetimeMs)
            f.last_ui_ok = f.previous_ok = false;
        if (g_settings.hud_enable && g_settings.hud_streamline && p.by_index && ensure_fg_snapshots()) {
            // This game frame's HUD-less picture and UI alpha, once per group (see pick_fg_tag).
            const uint32_t place = g_fg.cadence.place;
            const bool own_color = f.color_ok && f.color_index == p.present_index;
            if (own_color) p.scene_tag = f.scene_tag;
            if (!own_color) {
                TagEntry tag;
                const FgTag got = pick_fg_tag(g_tags_hudless, p, place, tag);
                count_fg_tag(got, place);
                if (got == FgTag::found || got == FgTag::late) {
                    p.sl_copy = hud_copy(tag.res.Get(), tag.extent);
                    if (p.sl_copy.ok) {
                        if (!tag.has_index) ++g_fg.depth.legacy_color;
                        if (tag.snapshot) {
                            ++g_fg.tag_copied;
                            p.scene_tag = tag.qpc;
                        }
                        p.sl_res = tag.res;
                        p.sl_state = tag.state;
                    }
                }
            }
            if (!own_color && !p.sl_res) pick_fg_input(p);
            const bool own = own_color || p.sl_res != nullptr;
            const bool own_mask = f.last_ui_ok && f.native_ui && f.mask_index == p.present_index;
            if (own && !own_mask && !p.sl_ui.res && !pick_ui(p, g_tags_alpha, true)) pick_ui(p, g_tags_ui, false);
            // Use a finished draw even if a generated picture arrived first. Do not
            // borrow colour from it: only the coverage computation may read it.
            if (p.scene_tag && g_settings.hud_patterns && !p.sl_ui.res && !own_mask &&
                (!f.last_ui_ok || f.mask_index != p.present_index || !f.draw_ui)) {
                TagEntry draw;
                const FgTag got = pick_fg_tag(g_tags_draw, p, place, draw, p.scene_tag);
                if ((got == FgTag::found || got == FgTag::late) && hud_copy(draw.res.Get(), nullptr).ok)
                    p.hud_draw = draw.res;
            }
            // Else the HUD-less picture of a frame before: the scene behind the HUD a frame or two earlier.
            if (own || (f.color_ok && uint32_t(p.present_index - f.color_index) <= kFgReuse)) {
                p.hudless = f.fg_color.Get();
                if (!p.sl_res && f.fg_input_time) {
                    p.fg_input_time = f.fg_input_time;
                    p.fg_input_index = f.fg_input_index;
                    p.fg_input_matched = f.fg_input_matched;
                }
                p.hud_source = p.fg_input_time ? HudSource::dlssg : HudSource::streamline;
                p.sl_has_index = !p.fg_input_time || p.fg_input_matched;
                p.sl_index = p.fg_input_time ? p.fg_input_index : own ? p.present_index : f.color_index;
                p.hud_match = p.sl_has_index && p.sl_index == p.present_index ? 2 : 1;
            }
        }
    } else {
        TagEntry tag;
        const int got = g_settings.hud_enable && g_settings.hud_streamline
                            ? pick_tag(g_tags_hudless, p.frame, p.by_index, p.present_index, tag, true)
                            : 0;
        std::lock_guard<std::mutex> lock(g_hud_mutex);
        const int k = g_hud_latest.load();
        const bool have = g_settings.hud_enable && k >= 0 && g_hud_frame[k].load() == p.frame;
        int hud_k = -1;
        bool tag_wins = false;
        if (got) tag_wins = tag.stale ? !have : !(have && g_hud_source[k].load() >= int(HudSource::streamline));
        HudCopy copy;
        if (tag_wins) copy = hud_copy(tag.res.Get(), tag.extent);
        if (tag_wins && copy.ok) {
            p.sl_res = tag.res;
            p.sl_state = tag.state;
            p.sl_has_index = tag.has_index;
            p.sl_index = tag.index;
            p.sl_stale = tag.stale;
            p.sl_copy = copy;
            p.hud_match = got;
            hud_k = have ? k : ((k + 1) & 1);
            g_hud_frame[hud_k] = p.frame;
            g_hud_source[hud_k] = int(HudSource::streamline);
            g_hud_latest = hud_k;
            p.hud_source = HudSource::streamline;
        } else if (have) {
            hud_k = k;
            p.hud_source = HudSource(g_hud_source[k].load());
        }
        if (hud_k >= 0) p.hudless = f.hud[hud_k].Get();
    }
    if (!g_fg.on && p.sl_res && p.hud_match == 2 && !pick_ui(p, g_tags_alpha, true)) pick_ui(p, g_tags_ui, false);

    // Depth: the Streamline depth tag, else the newest DLSS depth copy (also what the weapon mask uses). With frame
    // generation: the group's snapshot, else its game frame's tag, else the snapshot of a frame before.
    p.orbit = pivot_mode(g_settings) == 0 && p.cam_match == 2 && p.cam.pivot.distance > 0 &&
              !p.cam.reset && p.cam.orientation_ok && ms_since(p.cam.qpc) < 250.0
        ? p.cam.pivot.distance : chosen_pivot();
    if (g_settings.use_depth && !p.cam.ngx && !g_fg.on) {
        p.depth_match = pick_tag(g_tags_depth, p.frame, p.by_index, p.present_index, p.sl_depth);
    } else if (g_settings.use_depth && !p.cam.ngx && p.by_index) {
        if (f.depth_ok && f.depth_source == DepthSource::dlss &&
            (uint32_t(p.present_index - f.depth_index) > 1 || ms_since(f.depth_eval) > 100.0))
            f.depth_ok = f.character_ok = false;
        if (f.depth_ok && f.depth_index == p.present_index) {
            p.fg_depth_cached = true;
            p.depth_match = 2;
            ++g_fg.depth.cached;
        } else {
            const FgTag got = pick_fg_tag(g_tags_depth, p, g_fg.cadence.place, p.sl_depth);
            if (got == FgTag::found || got == FgTag::late) {
                if (!p.sl_depth.has_index) ++g_fg.depth.legacy;
                p.depth_match = 2;
            } else {
                p.sl_depth = TagEntry{};
                if (f.depth_ok && f.depth_source != DepthSource::dlss && uint32_t(p.present_index - f.depth_index) <= kFgReuse) {
                    p.fg_depth_cached = true;
                    p.depth_match = 1;
                }
            }
        }
    }
    if (g_settings.weapon_mask || (g_settings.use_depth && !p.depth_match)) {
        std::lock_guard<std::mutex> lock(g_depth_mutex);
        bool paired = false;
        const int k = depth_copy_for(p, &paired);
        const bool written = k >= 0 && depth_written(k);
        const bool early = g_fg.on && paired && !written &&
                           ordered_copy(g_depth[k].ticket, g_depth[k].after_present + 1, p.present_index, g_fg.exact);
        g_fg.early_depth += early;
        if (g_fg.on && k < 0) {
            ++g_fg.depth.unmatched;
        } else if (g_fg.on && !written && !early) {
            ++g_fg.depth.pending;
            if (paired && bridge_depth(f, p, g_depth[k])) {
                p.fg_depth_cached = p.fg_depth_bridge = true;
                p.depth_match = 1;
                ++g_fg.depth.bridged;
            }
        } else if (k >= 0 && g_depth[k].tex && depth_current(p, g_depth[k], paired)) {
            // Reserve before releasing the lock. A skipped submission leaves
            // the entry pinned only until the next successful submission.
            g_depth[k].read_until = g_dev.fence_next + 1;
            p.depth_tex = g_depth[k].tex;
            // Only the camera of the same frame says how its scenery moved.
            if (g_depth[k].has_vectors && p.cam_match == 2 && (g_fg.on ? paired : std::fabs(qpc_ms(g_depth[k].eval_qpc - p.cam.qpc)) < 10.0))
                p.vectors = g_depth[k].vectors;
            p.depth_w = g_depth[k].w;
            p.depth_h = g_depth[k].h;
            p.depth_inverted = g_depth[k].inverted;
            prepare_relative_depth(p, f, g_depth[k]);
            // (ReShade.log: how far the evaluation is from the frame's own camera, to confirm the pairing)
            if (paired && !p.depth_match && p.cam_match == 2) {
                p.paired_eval = g_depth[k].eval_qpc;
                p.depth_match = 2;
                const float lag = float(qpc_ms(g_depth[k].eval_qpc - p.cam.qpc));
                auto& d = g_fg.depth;
                d.min_ms = d.frames ? std::min(d.min_ms, lag) : lag;
                d.max_ms = d.frames ? std::max(d.max_ms, lag) : lag;
                ++d.frames;
                if (!g_fg.logged_depth) {
                    logf(Log::info, "FG depth: GPU completed DLSS copy for frame %u, picture %u, age %.2f ms",
                         p.present_index, g_fg.cadence.place + 1, ms_since(p.paired_eval));
                    g_fg.logged_depth = true;
                }
            }
        }
    }
    st.depth_seen = p.depth_tex != nullptr || p.depth_match != 0;

    // The warp's projection: its near plane at the game's (not much closer than the pivot needs, for depth
    // precision), a range of a few thousand times that.
    if (current_direct_camera(p)) {
        p.depth_time = p.cam.qpc;
        p.depth_shot = p.cam.shot;
    }
    if (p.relative_depth && pivot_mode(g_settings) == 0) p.orbit = 0.0f;
    if (p.depth_time && p.depth_tex && pivot_mode(g_settings) == 0 &&
        character_protection(g_settings) && !first_person() && p.orbit < kThirdPersonPivot) {
        const float z = f.depth_pivot.get(p.depth_shot, p.depth_time);
        if (z >= kThirdPersonPivot) {
            p.orbit = z;
            p.depth_pivot = true;
        }
    }
    float near_o = p.cam_match && p.cam.depth_ok ? p.cam.near_dist : 0.1f;
    near_o = std::clamp(std::max(near_o, p.orbit * 0.02f), 1e-4f, 100.0f);
    p.near_o = near_o;
    p.far_o = std::max(near_o * 4000.0f, p.orbit * 200.0f);

    // ReShade.log: the first frames, and again now and then (what the HUD and depth handling use changes).
    static int logged = 0;
    static int64_t last_logged = 0;
    if ((logged < 3 || ms_since(last_logged) > 60000.0) && (p.hud_match || p.depth_match || p.hudless)) {
        ++logged;
        last_logged = qpc_now();
        const auto describe = [](int match, bool has, uint32_t index, char* out, size_t n) {
            if (!match)
                std::snprintf(out, n, "none");
            else if (has)
                std::snprintf(out, n, "frame %u (%s)", index, match == 2 ? "the presented one" : "newest");
            else
                std::snprintf(out, n, "newest (no frame token)");
        };
        char hud[96], depth[64], cam[64];
        describe(p.hud_match, p.sl_has_index, p.sl_index, hud, sizeof(hud));
        if (p.sl_stale) std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", tagged long ago");
        if (p.sl_copy.use_box)
            std::snprintf(hud + std::strlen(hud), sizeof(hud) - std::strlen(hud), ", area %ux%u at %u,%u", p.sl_copy.box.right - p.sl_copy.box.left,
                          p.sl_copy.box.bottom - p.sl_copy.box.top, p.sl_copy.box.left, p.sl_copy.box.top);
        if (p.fg_depth_cached)
            std::snprintf(depth, sizeof(depth), "frame %u (cached)", f.depth_index);
        else if (p.paired_eval)
            std::snprintf(depth, sizeof(depth), "frame %u (DLSS)", p.present_index);
        else if (p.depth_match == 2 && !p.sl_depth.has_index && p.sl_depth.tag_batch)
            std::snprintf(depth, sizeof(depth), "frame %u (camera batch)", p.present_index);
        else
            describe(p.depth_match, p.sl_depth.has_index, p.sl_depth.index, depth, sizeof(depth));
        describe(p.cam_match, p.cam.has_index, p.cam.index, cam, sizeof(cam));
        char presented[48] = "unknown (no Reflex marker)";
        if (p.by_index) std::snprintf(presented, sizeof(presented), "%u", p.present_index);
        logf(Log::info,
             "capture: presented frame %s; HUD-less picture: %s; Streamline HUD-less tag: %s; depth tag: %s; camera: %s; Reflex present markers "
             "not the game's, ignored: %llu of other swap chains, %llu on the add-on's threads",
             presented, p.hudless ? hud_source_name(p.hud_source) : "none", hud, depth, cam,
             static_cast<unsigned long long>(hooks::g_info.foreign_present_markers.load()),
             static_cast<unsigned long long>(hooks::g_info.own_thread_markers.load()));
    }
    return true;
}

// Consume a vector texture only while the matching depth can also be read. Do not transition a game texture
// with an unknown state or interpret a packed/biased vector format as floating point motion.
bool character_motion(const Prep& p, TagEntry& tag, uint32_t& width, uint32_t& height) {
    if (!p.cam.motion_ok || p.cam.reset || p.depth_source != DepthSource::streamline || p.depth_match != 2 || p.fg_depth_cached ||
        !p.by_index || !p.cam.has_index || p.cam.index != p.present_index) return false;
    if (g_fg.on) {
        const FgTag got = pick_fg_tag(g_tags_motion, p, g_fg.cadence.place, tag);
        if (got != FgTag::found && got != FgTag::late) return false;
    } else if (pick_tag(g_tags_motion, p.frame, true, p.present_index, tag) != 2) {
        return false;
    }
    const auto d = tag.res->GetDesc();
    if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1 ||
        (d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) || tag.state == D3D12_RESOURCE_STATES(~0u) || !(tag.state & kNpsr) ||
        (d.Format != DXGI_FORMAT_R16G16_FLOAT && d.Format != DXGI_FORMAT_R32G32_FLOAT) || tag.extent[0] || tag.extent[1])
        return false;
    const uint32_t w = tag.extent[2] ? tag.extent[2] : uint32_t(d.Width);
    const uint32_t h = tag.extent[3] ? tag.extent[3] : d.Height;
    if (w > d.Width || h > d.Height || !w || !h) return false;
    width = w;
    height = h;
    return true;
}

// Shared by ordinary and generated pictures. The presenter reuses this mask for each warp of the captured colour.
// The mask also limits how much character colour bleeds into the background during an orbit.
void record_character_mask(Prep& p, ID3D12Resource* depth, ID3D12Resource* mask) {
    const bool paired = p.cam_match == 2 || ((current_direct_camera(p) || p.relative_depth) && p.depth_source == DepthSource::dlss);
    if (!character_protection(g_settings) || !paired || p.depth_source == DepthSource::none || !(p.orbit >= kThirdPersonPivot)) return;
    Frame& f = g_frame;
    auto* L = p.L;
    p.masked = p.character_mask = true;
    const bool own_snapshot = g_fg.on && f.depth_ok && f.depth_index == p.present_index;
    const bool cached = p.fg_depth_cached && (own_snapshot || p.fg_depth_bridge) && f.character_ok;
    const auto& cadence = g_fg.cadence;
    const bool interpolate = own_snapshot && p.generated && cadence.size >= 2 && cadence.size <= 8 &&
                             !p.cam.reset && g_dev.pso_character_phase;
    if (cached && (!interpolate || f.character_phases != cadence.size)) {
        record_copy(L, f.fg_character.Get(), kNpsr, mask, nullptr, kAllSrv);
        p.character_motion = f.character_motion;
        return;
    }

    struct {
        uint32_t w, h;
        float near_o, far_o, pivot, lin_a, lin_b;
        uint32_t radius, mv_w, mv_h;
        float scale[2], to_previous[16];
        uint32_t depth_pivot, phases, phase_bit, compare_scene;
    } c{p.w, p.h, p.near_o, p.far_o, p.orbit, p.cam.lin_a, p.cam.lin_b, p.h >= 1400 ? 3u : p.h >= 1080 ? 2u : 1u};
    static_assert(sizeof(c) == 32 * sizeof(uint32_t));
    c.depth_pivot = p.depth_pivot;
    TagEntry tag;
    p.character_motion = cached ? f.character_motion : character_motion(p, tag, c.mv_w, c.mv_h);
    if (!cached && p.character_motion) {
        std::memcpy(c.scale, p.cam.mv_scale, sizeof(c.scale));
        std::memcpy(c.to_previous, p.cam.clip_to_prev, sizeof(c.to_previous));
        p.slot->held[5] = tag.res;
    }
    if (interpolate && p.character_motion) {
        if (!f.fg_silhouettes)
            f.fg_silhouettes = make_texture(p.w, p.h, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                            kNpsr, L"Reflex2Warp FG character silhouettes");
        if (f.fg_silhouettes) c.phases = cadence.size;
    }
    const auto ua = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    auto* paths = c.phases ? f.fg_silhouettes.Get() : nullptr;
    c.compare_scene = paths && p.hudless && p.hud_match == 2;
    write_srv(p.base + kMaskSrv, depth, kWarpDepthFormat);
    auto* vectors = !cached && p.character_motion ? tag.res.Get() : nullptr;
    write_srv(p.base + kMaskSrv + 1, vectors, vectors ? vectors->GetDesc().Format : DXGI_FORMAT_R16G16_FLOAT);
    write_srv(p.base + kMaskSrv + 2, c.compare_scene ? f.bb_copy.Get() : nullptr, typed_format(f.format));
    write_srv(p.base + kMaskSrv + 3, c.compare_scene ? p.hudless : nullptr, typed_format(f.format));
    write_uav(p.base + kMaskUav + 1, paths, DXGI_FORMAT_R32_UINT);
    L->SetComputeRootDescriptorTable(1, gpu_at(p.base + kMaskSrv));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kMaskUav));
    const auto dispatch = [&](ID3D12PipelineState* shader) {
        L->SetPipelineState(shader);
        L->SetComputeRoot32BitConstants(0, 32, &c, 0);
        L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    };
    D3D12_RESOURCE_BARRIER order{};
    order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    order.UAV.pResource = paths;
    if (paths) barrier(L, paths, kNpsr, ua);
    barrier(L, mask, kAllSrv, ua);
    if (!cached) {
        if (paths) {
            dispatch(g_dev.pso_character_phase.Get());  // zero before atomic projections
            L->ResourceBarrier(1, &order);
        }
        dispatch(g_dev.pso_character_mask.Get());
        barrier(L, mask, ua, kAllSrv);
    }
    if (!cached && own_snapshot && p.depth_source == f.depth_source && (p.fg_depth_cached || p.sl_depth.res || p.paired_eval)) {
        if (!f.fg_character) f.fg_character = make_texture(p.w, p.h, kMaskFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                          L"Reflex2Warp FG character mask");
        if (f.fg_character) {
            record_copy(L, mask, kAllSrv, f.fg_character.Get());
            f.character_ok = true;
            f.character_motion = p.character_motion;
            f.character_phases = c.phases;
        }
    }
    if (paths) {
        if (!cached) {
            L->ResourceBarrier(1, &order);
            barrier(L, mask, kAllSrv, ua);
        }
        c.phase_bit = 1u << cadence.place;
        dispatch(g_dev.pso_character_phase.Get());
        ++g_fg.projected_masks;
        barrier(L, paths, ua, kNpsr);
        barrier(L, mask, ua, kAllSrv);
    }
    if (cached) return;
    static int64_t last_log = 0;
    if (ms_since(last_log) > 10000.0) {
        logf(Log::info, "third-person protection: frame %u, pivot %.2f, depth match %d, motion %ux%u, scale %g,%g, FG %d",
             p.present_index, p.orbit, p.depth_match, c.mv_w, c.mv_h, c.scale[0], c.scale[1], int(g_fg.on));
        last_log = qpc_now();
    }
}

// First person: finds the scenery among what is nearer than the limit (kNearSplit), once for each game frame whose own
// depth, motion vectors and camera are at hand. Later pictures of the frame use what it found.
void split_near(Prep& p, ID3D12Resource* depth) {
    Frame& f = g_frame;
    if (!p.vectors || p.fg_depth_cached || !p.cam.clip_ok || !p.cam.depth_ok || p.cam.reset || !p.depth_w || !p.depth_h) return;
    if (!f.scenery) {
        f.scenery = make_texture(p.w, p.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp near scenery");
        f.near_proof = make_buffer(kProofBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                   D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp near scenery proof");
        if (!f.scenery || !f.near_proof) {
            f.scenery.Reset();
            return;
        }
    }
    auto* L = p.L;
    const UINT base = p.base;
    const auto ua = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    // Where what is held will be in the frame's generated pictures. The first of them comes here, the others use it too.
    uint32_t pictures = p.generated ? std::min(g_fg.cadence.size, 8u) : 0;
    if (pictures > 1 && !f.paths)
        f.paths = make_texture((p.w + 1) / 2, (p.h + 1) / 2, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr,
                               L"Reflex2Warp near paths");
    if (!f.paths) pictures = 0;
    struct {
        uint32_t w, h;
        float near_o, far_o, limit, lin_a, lin_b;
        uint32_t turn;
        float to_previous[16];
        uint32_t source_w, source_h, pictures, begin;
    } c{p.w, p.h, p.near_o, p.far_o, g_settings.near_exclude, p.cam.lin_a, p.cam.lin_b, uint32_t(f.near_turn ^= true), {},
        p.depth_w, p.depth_h, pictures, 1};
    std::memcpy(c.to_previous, p.cam.clip_to_prev, sizeof(c.to_previous));
    write_srv(base + kSplitSrv, depth, kWarpDepthFormat);
    write_srv(base + kSplitSrv + 1, p.vectors.Get(), DXGI_FORMAT_R16G16_FLOAT);
    write_uav(base + kSplitUav, f.scenery.Get(), kMaskFormat);
    write_uav_raw(base + kSplitUav + 1, f.near_proof.Get(), kProofBytes);
    write_uav(base + kSplitUav + 2, pictures ? f.paths.Get() : nullptr, DXGI_FORMAT_R32_UINT);
    barrier(L, f.scenery.Get(), kNpsr, ua);
    barrier(L, f.near_proof.Get(), D3D12_RESOURCE_STATE_COMMON, ua);
    L->SetPipelineState(g_dev.pso_near_split.Get());
    L->SetComputeRootDescriptorTable(1, gpu_at(base + kSplitSrv));
    L->SetComputeRootDescriptorTable(2, gpu_at(base + kSplitUav));
    if (pictures) barrier(L, f.paths.Get(), kNpsr, ua);
    L->SetComputeRoot32BitConstants(0, sizeof(c) / 4, &c, 0);
    L->Dispatch(pictures ? ((p.w + 1) / 2 + 15) / 16 : 1, pictures ? ((p.h + 1) / 2 + 15) / 16 : 1, 1);
    D3D12_RESOURCE_BARRIER order{};
    order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // no resource named: both the score and `paths`
    L->ResourceBarrier(1, &order);
    c.begin = 0;
    L->SetComputeRoot32BitConstants(0, sizeof(c) / 4, &c, 0);
    L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    if (pictures) {
        barrier(L, f.paths.Get(), ua, kNpsr);
        f.paths_index = p.present_index;
        f.paths_pictures = pictures;
    }
    barrier(L, f.scenery.Get(), ua, kNpsr);
    barrier(L, f.near_proof.Get(), ua, D3D12_RESOURCE_STATE_COPY_SOURCE);
    L->CopyBufferRegion(p.slot->near_score.Get(), 0, f.near_proof.Get(), 0, kProofBytes);
    barrier(L, f.near_proof.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    p.slot->held[8] = p.vectors;
    p.slot->near_pending = true;
    ++g_fg.near_splits;
}

// A difference mask has an adjacent R8 fallback. For native Streamline
// UI we already retained the previous render's measured colour and alpha.
void prepare_fg_mask(Frame& f, uint32_t index, bool native, bool streamline) {
    if (!native && f.last_ui_ok && !f.native_ui && index == f.mask_index) return;  // late draw replaces an estimate
    f.previous_ok = false;
    if (!f.last_ui_ok || native != f.native_ui || index != f.mask_index + 1) return;
    if (native) {
        f.previous_ok = streamline && f.streamline_alpha && f.render_ok && f.render_index == f.mask_index;
        f.previous_index = f.mask_index;
        return;
    }
    if (!f.previous_ui)
        f.previous_ui = make_texture(f.w, f.h, kMaskFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                     kAllSrv, L"Reflex2Warp previous FG HUD mask");
    if (!f.previous_ui) return;
    f.last_ui.Swap(f.previous_ui);
    f.mask_slot ^= 1;
    f.previous_index = f.mask_index;
    f.previous_ok = true;
}

// Frame copy, HUD-less copy, the warp's depth (into `depth_target`), HUD layer (into `ui_target`) and no-warp
// mask (into `mask_target`). The back buffer goes from PRESENT to `bb_after`.
void record_common(Prep& p, ID3D12Resource* ui_target, ID3D12Resource* mask_target, ID3D12Resource* depth_target,
                   D3D12_RESOURCE_STATES bb_after) {
    Frame& f = g_frame;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT base = p.base;
    const DXGI_FORMAT view_format = typed_format(f.format);

    // Descriptors of this slot (the GPU reads them when it runs the list).
    write_srv(base + kCovSrv + 0, p.hud_draw ? p.hud_draw.Get() : f.bb_copy.Get(), view_format);
    write_srv(base + kCovSrv + 1, p.hudless, view_format);  // (null when there is none)
    write_srv(base + kCovSrv + 2, p.sl_ui.res.Get(), p.sl_ui.res ? p.ui_format : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_uav(base + kCovUav + 0, g_fg.on ? nullptr : ui_target, kWarpFormat);
    write_uav_raw(base + kCovUav + 1, s.stats.Get(), kStatsBytes);
    if (p.depth_tex) write_srv(base + kMaskSrv + 0, p.depth_tex.Get(), kDepthCopyFormat);
    write_uav(base + kMaskUav + 0, mask_target, kMaskFormat);
    write_uav(base + kFillUav + 0, depth_target, kWarpDepthFormat);

    // 1. Copy of the finished frame.
    {
        D3D12_RESOURCE_BARRIER b[2] = {transition(p.bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(f.bb_copy.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_DEST)};
        L->ResourceBarrier(2, b);
        L->CopyResource(f.bb_copy.Get(), p.bb);
        D3D12_RESOURCE_BARRIER a[2] = {transition(p.bb, D3D12_RESOURCE_STATE_COPY_SOURCE, bb_after),
                                       transition(f.bb_copy.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kNpsr)};
        L->ResourceBarrier(2, a);
    }
    // 2. A Streamline HUD-less tag or its private, frame-indexed copy.
    if (p.sl_res) {
        record_copy(L, p.sl_res.Get(), p.sl_state, p.hudless, p.sl_copy.use_box ? &p.sl_copy.box : nullptr);
        s.held[0] = p.sl_res;
        if (g_fg.on) {
            f.color_ok = true;
            f.color_sdr = g_capture.sdr;
            f.color_index = p.present_index;
            f.scene_tag = p.scene_tag;
            f.fg_input_time = p.fg_input_time;
            f.fg_input_index = p.fg_input_index;
            f.fg_input_matched = p.fg_input_matched;
        }
        ++g_captures[int(p.hud_source)];
    }

    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetComputeRootSignature(g_dev.cs_rs.Get());
    const UINT gx = (p.w + 15) / 16, gy = (p.h + 15) / 16;

    // 3. The warp's depth: the game's depth turned into the warp's projection when the game's projection is
    //    known (Streamline camera constants), else the far plane everywhere (a turn around the camera itself
    //    does not depend on depth).
    if (p.fg_depth_cached) {
        record_copy(L, f.fg_depth.Get(), kNpsr, depth_target);
        p.depth_source = f.depth_source;
        p.near_o = f.depth_near;
        p.far_o = f.depth_far;
    } else {
        ID3D12Resource* src = nullptr;
        DXGI_FORMAT src_format = DXGI_FORMAT_UNKNOWN;
        D3D12_RESOURCE_STATES src_state = kNpsr;
        uint32_t bx = 0, by = 0, ew = 0, eh = 0;
        const bool projection = g_settings.use_depth && p.cam_match && p.cam.depth_ok;
        if (projection && p.sl_depth.res) {
            const D3D12_RESOURCE_DESC dd = p.sl_depth.res->GetDesc();
            const DXGI_FORMAT sf = depth_srv_format(dd.Format);
            if (sf != DXGI_FORMAT_UNKNOWN && dd.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && dd.SampleDesc.Count == 1 &&
                dd.DepthOrArraySize == 1 && !(dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) && p.sl_depth.state != D3D12_RESOURCE_STATES(~0u)) {
                src = p.sl_depth.res.Get();
                src_format = sf;
                src_state = p.sl_depth.state;
                by = p.sl_depth.extent[0];
                bx = p.sl_depth.extent[1];
                ew = p.sl_depth.extent[2];
                eh = p.sl_depth.extent[3];
                if (!ew || !eh || uint64_t(bx) + ew > dd.Width || uint64_t(by) + eh > dd.Height) {
                    bx = by = 0;
                    ew = uint32_t(dd.Width);
                    eh = dd.Height;
                }
                p.depth_source = DepthSource::streamline;
            }
        }
        if (!src && (projection || p.relative_depth) && p.depth_tex && p.depth_w && p.depth_h) {
            src = p.depth_tex.Get();
            src_format = kDepthCopyFormat;
            src_state = kNpsr;
            ew = p.depth_w;
            eh = p.depth_h;
            p.depth_source = DepthSource::dlss;
        }
        if (src) {
            write_srv(base + kConvSrv, src, src_format);
            write_uav(base + kConvUav, depth_target, kWarpDepthFormat);
            const bool shoulders = p.relative_depth || p.cam.ue4;
            const bool probe = p.depth_shot && !p.grouped_camera &&
                               pivot_mode(g_settings) == 0 && character_protection(g_settings) && !first_person() &&
                               (p.depth_pivot || p.orbit < kThirdPersonPivot) &&
                               p.w >= UINT(shoulders ? kShoulderColumns : kProbeColumns) && p.h >= kProbeRows;
            write_uav_raw(base + kConvUav + 1, probe ? s.stats.Get() : nullptr, kStatsBytes);
            if (probe) {
                s.probe_qpc = p.depth_time;
                s.probe_shot = p.depth_shot;
                s.probe_shoulders = shoulders;
                s.probe_near = p.near_o;
                s.probe_far = p.far_o;
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            struct {
                uint32_t w, h, bx, by, ew, eh;
                float lin_a, lin_b, near_o, far_o;
                uint32_t pad[2];
            } c{p.w, p.h, bx, by, ew, eh, p.cam.lin_a, p.cam.lin_b, p.near_o, p.far_o, {uint32_t(probe), uint32_t(shoulders)}};
            if (p.relative_depth) {
                c.lin_a = p.depth_inverted ? 0.0f : 1.0f;
                c.lin_b = p.depth_inverted ? 0.1f : -0.1f;
            }
            const bool readable = (src_state & kNpsr) != 0;
            D3D12_RESOURCE_BARRIER b[2];
            UINT n = 0;
            // The converter samples mip zero of the depth plane. The game's stencil
            // plane can have a different state, even for a tag valid until Present.
            if (!readable) {
                b[n] = transition(src, src_state, kNpsr);
                b[n++].Transition.Subresource = 0;
            }
            b[n++] = transition(depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->ResourceBarrier(n, b);
            L->SetPipelineState(g_dev.pso_depth_convert.Get());
            L->SetComputeRoot32BitConstants(0, 12, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kConvSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kConvUav));
            L->Dispatch(gx, gy, 1);
            if (probe) {
                barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                L->CopyBufferRegion(s.readback.Get(), 4, s.stats.Get(), 4, kStatsBytes - 4);
            }
            n = 0;
            if (!readable) {
                b[n] = transition(src, kNpsr, src_state);
                b[n++].Transition.Subresource = 0;
            }
            b[n++] = transition(depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
            L->ResourceBarrier(n, b);
            const bool tagged = p.depth_source == DepthSource::streamline;
            if (tagged) s.held[2] = p.sl_depth.res;
            else s.held[3] = p.depth_tex;
            // Convert once. Subsequent pictures of this group read only our
            // present-queue snapshot, even as the game renders the next frame.
            if (g_fg.on && (tagged || p.paired_eval)) {
                if (!f.fg_depth) f.fg_depth = make_texture(p.w, p.h, kWarpDepthFormat, D3D12_RESOURCE_FLAG_NONE, kNpsr,
                                                          L"Reflex2Warp FG depth");
                if (f.fg_depth) {
                    record_copy(L, depth_target, kNpsr, f.fg_depth.Get());
                    f.depth_near = p.near_o;
                    f.depth_far = p.far_o;
                    f.depth_ok = true;
                    f.character_ok = false;
                    f.depth_index = p.present_index;
                    f.depth_source = p.depth_source;
                    f.depth_eval = p.paired_eval;
                    f.depth_camera = p.cam;
                }
            }
        } else {
            p.depth_source = DepthSource::none;
            struct {
                uint32_t w, h;
                float value;
                uint32_t pad;
            } c{p.w, p.h, 1.0f, 0};
            L->SetPipelineState(g_dev.pso_fill.Get());
            L->SetComputeRoot32BitConstants(0, 4, &c, 0);
            L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
            L->SetComputeRootDescriptorTable(2, gpu_at(base + kFillUav));
            barrier(L, depth_target, kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            L->Dispatch(gx, gy, 1);
            barrier(L, depth_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
        }
    }

    // 4. Native alpha, then an exact before/after pair, then a cadence estimate.
    // Never overwrite a mask made from the pair with an estimated original.
    const bool native = p.sl_ui.res != nullptr;
    const bool recent_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
    const bool estimate = (!f.last_ui_ok || f.mask_index != p.present_index) && g_fg.cadence.original();
    p.hud_measured = p.hudless && (!g_fg.on || native || (p.hud_match == 2 && (p.hud_draw || (!recent_native && estimate))));
    if (p.hud_measured) {
        const bool streamline = native && !p.fg_input_time;
        if (g_fg.on) {
            prepare_fg_mask(f, p.present_index, native, streamline && !p.cam.reset);
            f.render_ok = false;
        }
        // Only a fresh DLSS-G pair has the normalized RGBA layout. A
        // separately tagged alpha texture can arrive during snapshot reuse.
        const bool native_layer = g_fg.on && native && p.sl_res && p.fg_input_time && g_capture.sdr &&
                                  view_format != DXGI_FORMAT_R16G16B16A16_FLOAT;
        if (native_layer && !f.fg_layer)
            f.fg_layer = make_texture(p.w, p.h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                      kAllSrv, L"Reflex2Warp FG translucent UI");
        const bool split = native_layer && f.fg_layer;
        ID3D12Resource* dest = split ? f.fg_layer.Get() : g_fg.on ? f.last_ui.Get() : ui_target;
        write_uav(base + kCovUav + 2, g_fg.on ? dest : nullptr, split ? kFgLayerFormat : kMaskFormat);
        s.held[4] = p.sl_ui.res;
        s.held[6] = p.hud_draw;
        if (s.probe_qpc) barrier(L, s.stats.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
        L->CopyBufferRegion(s.stats.Get(), 0, g_dev.zeros.Get(), 0, sizeof(uint32_t));
        D3D12_RESOURCE_BARRIER b[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                                       transition(dest, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS)};
        L->ResourceBarrier(2, b);
        // A local copy immediately before the HUD draw and this frame's SDR
        // back buffer share a background. An FG or stale tag is not such a pair.
        const bool paired = !g_fg.on && !native && g_capture.sdr && p.cam.ue4 && current_direct_camera(p) &&
            (p.hud_source == HudSource::pattern_final || p.hud_source == HudSource::pattern_backbuffer);
        p.blend_ui = paired || (!g_fg.on && streamline);
        const uint32_t mode = streamline ? (g_fg.on ? 2u : 6u) + uint32_t(p.alpha_only) :
                              split ? 5u : native ? 8u : g_fg.on ? 1u : paired ? 4u : 0u;
        struct {
            uint32_t w, h;
            float threshold;
            uint32_t radius, mode, pad[3];
        } c{p.w, p.h, std::max(0.001f, g_settings.hud_threshold), uint32_t(std::clamp(g_settings.hud_dilate, 0, 4)), mode, {0, 0, 0}};
        L->SetPipelineState(g_dev.pso_coverage.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kCovSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kCovUav));
        L->Dispatch(gx, gy, 1);
        D3D12_RESOURCE_BARRIER a[2] = {transition(s.stats.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
                                       transition(dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv)};
        L->ResourceBarrier(2, a);
        L->CopyBufferRegion(s.readback.Get(), 0, s.stats.Get(), 0, sizeof(uint32_t));
        s.stats_pending = true;
        s.stats_pixels = p.w * p.h;
        s.stats_source = p.hud_source;
        s.stats_native = native;
        s.stats_draw = p.hud_draw != nullptr;
        s.stats_index = p.present_index;
        if (g_fg.on) {
            L->CopyBufferRegion(f.mask_count.Get(), f.mask_slot * sizeof(uint32_t), s.stats.Get(), 0, sizeof(uint32_t));
            barrier(L, f.mask_count.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            f.mask_index = p.present_index;
            f.last_ui_ok = true;
            f.native_ui = native;
            f.streamline_alpha = streamline;
            f.layer_valid = split;
            f.layer_paired = split && p.fg_input_paired;
            f.draw_ui = p.hud_draw != nullptr;
            ++(native ? g_fg.masks : g_fg.differences);
            if (p.hud_draw) ++g_fg.draws;
        }
    }
    // A short group can miss its original. Bridge just that gap if the new
    // scene is an exact match. Do not extend the life of a reused mask.
    if (g_fg.on) {
        const bool own_mask = f.last_ui_ok && f.mask_index == p.present_index;
        if (p.fg_input_time) {
            f.color_time = f.mask_time = p.fg_input_time;
        } else if (p.hud_match == 2) {
            f.color_time = qpc_now();
            if (own_mask) f.mask_time = f.color_time;
        }
        const bool reuse_native = f.last_ui_ok && f.native_ui && uint32_t(p.present_index - f.mask_index) <= kFgReuse;
        const bool reuse_difference = (p.generated || (g_overlay_mode && p.hud_match == 2)) && f.last_ui_ok && !f.native_ui &&
            (f.mask_index + 1 == p.present_index || (p.hud_match == 2 && uint32_t(p.present_index - f.mask_index) == kFgReuse));
        p.hud_used = p.hudless && (own_mask || reuse_native || reuse_difference);
        p.blend_ui = p.hud_used && (f.layer_valid || f.streamline_alpha);
    } else {
        p.hud_used = p.hud_measured && p.frame >= g_hud_untrusted_until;
    }

    // 5. Weapon mask from the DLSS depth.
    p.masked = g_settings.weapon_mask && p.depth_tex != nullptr;
    const bool near_mask = !p.masked && !p.relative_depth && !g_settings.weapon_mask && g_settings.near_exclude > 0.0f &&
                           p.depth_source != DepthSource::none && first_person();
    if (p.masked || near_mask) {
        // First-person passes share the table with character projection.
        // Reused slots can still refer to a previous frame or resolution.
        write_srv(base + kMaskSrv + 1, nullptr, DXGI_FORMAT_R16G16_FLOAT);
        write_srv(base + kMaskSrv + 2, nullptr, view_format);
        write_srv(base + kMaskSrv + 3, nullptr, view_format);
        write_uav(base + kMaskUav + 1, nullptr, DXGI_FORMAT_R32_UINT);
    }
    if (p.masked) {
        struct {
            uint32_t w, h, bx, by, ew, eh;
            float threshold;
            uint32_t inverted;
        } c{p.w, p.h, 0, 0, p.depth_w, p.depth_h, g_settings.weapon_depth, p.depth_inverted ? 1u : 0u};
        L->SetPipelineState(g_dev.pso_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        s.held[1] = p.depth_tex;
    }

    // 6. First-person cameras: what is nearer than the limit (the hands, the weapon) stays where it is, from the warp's
    //    own depth. (After chasmlol's reflex2-framewarp-reshade, MIT.)
    if (near_mask) {
        split_near(p, depth_target);
        write_srv(base + kMaskSrv + 0, depth_target, kWarpDepthFormat);
        write_srv(base + kMaskSrv + 1, f.scenery.Get(), kMaskFormat);
        write_srv_raw(base + kMaskSrv + 2, f.scenery ? f.near_proof.Get() : nullptr, kProofBytes);
        const bool moved = p.generated && f.paths && f.paths_index == p.present_index && f.paths_pictures == g_fg.cadence.size;
        write_srv(base + kMaskSrv + 3, moved ? f.paths.Get() : nullptr, DXGI_FORMAT_R32_UINT);
        g_fg.near_moved += moved;
        struct {
            uint32_t w, h;
            float near_o, far_o, limit;
            uint32_t radius, place, pad;
        } c{p.w, p.h, p.near_o, p.far_o, g_settings.near_exclude, (p.h >= 1400 ? 3u : p.h >= 1080 ? 2u : 1u) + moved,
            moved ? 1u << g_fg.cadence.place : 0u, 0};
        L->SetPipelineState(g_dev.pso_near_mask.Get());
        L->SetComputeRoot32BitConstants(0, 8, &c, 0);
        L->SetComputeRootDescriptorTable(1, gpu_at(base + kMaskSrv));
        L->SetComputeRootDescriptorTable(2, gpu_at(base + kMaskUav));
        barrier(L, mask_target, kAllSrv, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        L->Dispatch(gx, gy, 1);
        barrier(L, mask_target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kAllSrv);
        p.masked = true;
    }
    if (!p.masked) record_character_mask(p, depth_target, mask_target);
}

// The frame's camera model: the mouse position it was rendered with, how the game's camera turns, and the
// projection its depth texture was written with (record_common).
CamParams make_cam(const Prep& p, WarpStatus& st) {
    CamParams c;
    int64_t rx = 0, ry = 0, rq = 0;
    // A later INPUT_SAMPLE for the same token can replace SIMULATION_START.
    // Use the exact counts that went with this camera's input time. When a
    // marker was unavailable, constants arrival is a conservative estimate.
    if ((g_fg.on || (g_overlay_mode && !p.cam.reset)) && g_settings.follow_game_camera &&
        g_settings.use_markers && p.by_index && p.cam_match == 2 &&
        !p.cam.ngx && p.cam.has_index && p.cam.index == p.present_index && p.cam.orientation_ok && p.cam.input_qpc &&
        ms_since(p.cam.qpc) < 250.0) {
        c.ref_lead_x = p.cam.input_lead_x;
        c.ref_lead_y = p.cam.input_lead_y;
        rx = p.cam.input_x;
        ry = p.cam.input_y;
        rq = p.cam.input_qpc;
        st.reference_from_markers = p.cam.input_marker;
        c.paired_input = true;
    } else if (g_settings.use_markers && p.by_index && hooks::frame_ref(p.present_index, rx, ry, rq, &c.ref_lead_x, &c.ref_lead_y)) {
        st.reference_from_markers = true;
    } else {
        const uint64_t k = uint64_t(std::clamp(g_settings.presents_ago, 0, 8));
        const uint64_t i = p.frame >= k ? p.frame - k : 0;
        c.ref_lead_x = g_hist_lx[i % 32];
        c.ref_lead_y = g_hist_ly[i % 32];
        rx = g_hist_x[i % 32];
        ry = g_hist_y[i % 32];
        rq = g_hist_qpc[i % 32];
    }
    c.ref_x = rx;
    c.ref_y = ry;
    c.ref_qpc = rq;
    constexpr float d2r = 3.14159265358979f / 180.0f;
    // Degrees per count: measured from the game's camera unless set by hand (signed: see camera.h).
    float yaw = 0.0f, pitch = 0.0f;
    const char* source = "";
    camera::sensitivity(yaw, pitch, &source);
    if (p.relative_depth && g_settings.sens_auto) source = "fallback value, no camera matrices";
    c.yaw_per_count = yaw * d2r;
    c.pitch_per_count = pitch * d2r;
    const auto measured = camera::measured();
    g_ahead.yaw = c.yaw_per_count;
    g_ahead.pitch = c.pitch_per_count;
    g_ahead.trust_x = !g_settings.sens_auto || measured.yaw_ok;
    g_ahead.trust_y = !g_settings.sens_auto || measured.pitch_ok;
    g_ahead.looks(p.cam_match && p.cam.orientation_ok ? p.cam.pitch : NAN, p.cam.input_y);
    g_ahead.follows = camera::follows_mouse() == 1;
    if (g_ahead.pause(qpc_now()) == 0) {
        const auto ahead = int64_t(g_ahead.ahead());
        if (g_ahead.trust_x) c.ahead_x = ahead;
        if (g_ahead.vertical && g_ahead.trust_y) c.ahead_y = ahead;
    }
    st.sens_yaw = yaw;
    st.sens_pitch = pitch;
    std::snprintf(st.sens_source, sizeof(st.sens_source), "%s", source);
    c.max_angle = std::max(0.0f, g_settings.max_angle) * d2r;
    c.extra_yaw = g_settings.test_yaw * d2r;
    c.aspect = float(p.w) / float(std::max(1u, p.h));
    if (g_settings.auto_fov && p.cam_match && p.cam.vfov > 0.05f && p.cam.vfov < 3.0f) {
        c.vfov = p.cam.vfov;
    } else {
        const float fov = std::clamp(g_settings.fov, 10.0f, 170.0f) * d2r;
        c.vfov = g_settings.fov_horizontal ? 2.0f * std::atan(std::tan(fov * 0.5f) / c.aspect) : fov;
    }
    c.pitch0 = p.cam_match && p.cam.orientation_ok ? p.cam.pitch : 0.0f;
    // Turning around a point in front of the camera moves near things differently from far ones: only
    // with the game's depth.
    c.orbit = p.depth_source != DepthSource::none ? p.orbit : 0.0f;
    c.character_mask = p.character_mask;
    c.depth_pivot = p.depth_pivot && c.character_mask;
    c.near_o = p.near_o;
    c.far_o = p.far_o;
    c.depth = p.depth_source != DepthSource::none;
    c.relative_depth = p.relative_depth && c.depth;
    c.picture_period = p.picture_period;
    c.hold_picture = c.relative_depth && p.depth_time == p.depth_shot;
    c.inverted_depth = p.depth_inverted;
    // Never substitute a full-screen raw mouse turn for one missing depth
    // image during a protected orbit. A sustained loss returns to mouse mode.
    const bool gap = !c.depth && !g_fg.on && !p.cam_match && !p.cam.ngx && character_protection(g_settings) &&
                     pivot_mode(g_settings) == 0 && g_frame.relative_shot && p.frame > g_frame.relative_frame &&
                     p.frame - g_frame.relative_frame <= 2 &&
                     ms_since(g_frame.relative_time) <= 100.0 && g_frame.depth_pivot.get(g_frame.relative_shot, g_frame.relative_time) > 0;
    c.hold_picture |= gap;
    c.direct = p.cam.ngx || (!p.cam_match && !c.relative_depth && hooks::g_info.ngx_camera_qpc.load() > hooks::g_info.constants_qpc.load());
    c.ue4 = p.cam.ue4 && current_direct_camera(p);
    c.blend_ui = p.blend_ui && p.hud_used;
    // A missed direct evaluation (e.g. a temporary switch from RR to SR) has no base pose.
    // Do not use a future/previous camera as this frame's or fall back to a large raw turn.
    if ((p.cam_match == 2 || current_direct_camera(p)) &&
        p.cam.orientation_ok && ms_since(p.cam.qpc) < (c.direct ? 100.0 : 250.0)) c.base = camera::pose_of(p.cam);
    if (pivot_mode(g_settings) != 0 || c.depth_pivot || !c.depth || c.direct || p.cam_match != 2 || p.cam.reset)
        c.base.pivot = {};
    else if (c.base.pivot.distance > 0) c.orbit = c.base.pivot.distance;
    if (g_fg.on && !c.direct && character_protection(g_settings) && p.orbit >= kThirdPersonPivot &&
        (!c.depth || p.unmatched_snapshot())) c.missing_subject_depth = true;
    if (c.relative_depth) {
        const auto& probe = g_frame.depth_pivot;
        g_frame.protection.record(p.depth_shot, pivot_mode(g_settings) == 0 && character_protection(g_settings),
                                  c.depth, c.character_mask, c.depth_pivot && probe.confirmed < probe.last);
        static int64_t last_relative_log = 0;
        if (!last_relative_log || ms_since(last_relative_log) > 5000.0) {
            last_relative_log = qpc_now();
            logf(Log::info, "DLSS without camera matrices: present %llu, depth %ux%u, reversed %d, motion grid %d, turn source %d, relative pivot %.3f, character mask %d",
                 (unsigned long long)p.frame, p.depth_w, p.depth_h, int(c.inverted_depth), int(p.flow != nullptr),
                 g_turn_source.load(), c.orbit, int(c.character_mask));
            g_frame.protection.report();
        }
    }
    if (gap) g_frame.protection.record(g_frame.relative_shot, true, false, false, false);
    if (c.direct) {
        if (g_fg.on && p.by_index && g_fg.cadence.size) c.base.present_step = g_fg.cadence.size;
        const auto& probe = g_frame.depth_pivot;
        const bool automatic = pivot_mode(g_settings) == 0 && character_protection(g_settings) && !first_person();
        c.missing_subject_depth = automatic && !c.depth && probe.get(p.cam) >= kThirdPersonPivot;
        g_frame.protection.record(p.cam.shot, automatic,
                                  c.depth, c.character_mask, c.depth_pivot && probe.confirmed < probe.last);
        static int64_t last_log = 0;
        if (ms_since(last_log) >= 5000.0) {
            last_log = qpc_now();
            int samples = 0;
            camera::pivot_estimate(&samples);
            logf(Log::info, "%s: present %llu, camera %s, age %.1f ms, vertical FOV %.1f, depth %ux%u, near %.5f, pivot %.3f (%d samples), character mask %d, depth pivot %d",
                 p.cam.ue4 ? "UE4 camera" : "direct DLSS", (unsigned long long)p.frame, c.base.ok ? "current" : "unmatched", p.cam.qpc ? ms_since(p.cam.qpc) : -1.0,
                 c.vfov / d2r, c.depth ? p.depth_w : 0, c.depth ? p.depth_h : 0, c.base.scale, c.orbit, samples, int(c.character_mask), int(c.depth_pivot));
            g_frame.protection.report();
        }
    }
    const float half = std::tan(c.vfov * 0.5f);
    g_ahead.undo_yaw = turn_range(c, half * c.aspect, g_fg.on, g_overlay_mode);
    g_ahead.undo_pitch = turn_range(c, half, g_fg.on, g_overlay_mode);
    st.vfov_deg = c.vfov / d2r;
    st.pitch_deg = c.pitch0 / d2r;
    st.aspect = c.aspect;
    st.depth_source = p.depth_source;
    st.hud_match = p.hud_match;
    if (g_fg.on && p.hud_used) {
        st.fg_native_ui = g_frame.native_ui;
        st.fg_paired_ui = g_frame.draw_ui;
        st.fg_reused_ui = g_frame.mask_index != p.present_index;
    }
    st.hud_stale = p.sl_stale;
    st.depth_match = p.depth_match;
    st.camera_match = p.cam_match;
    st.direct_camera = c.direct;
    st.ue4_camera = p.cam.ue4;
    st.direct_matched = c.direct && c.base.ok;
    st.relative_depth = c.relative_depth;
    st.character_mask = p.character_mask;
    st.character_motion = p.character_motion;
    return c;
}

// The camera model of a picture DLSS Frame Generation made: part of the way (t) from the game's frame before to its own.
CamParams lerp_cam(const CamParams& a, const CamParams& b, float t) {
    CamParams c = b;
    const auto mix = [t](int64_t x, int64_t y) { return x + int64_t(std::llround(double(y - x) * double(t))); };
    c.ref_lead_x = mix(a.ref_lead_x, b.ref_lead_x);
    c.ref_lead_y = mix(a.ref_lead_y, b.ref_lead_y);
    c.ref_x = mix(a.ref_x, b.ref_x);
    c.ref_y = mix(a.ref_y, b.ref_y);
    // Without the frame before's input (a camera recovered without its marker) the counts are unknown: 0.
    c.ref_qpc = a.ref_qpc && b.ref_qpc ? mix(a.ref_qpc, b.ref_qpc) : 0;
    c.pitch0 = a.pitch0 + (b.pitch0 - a.pitch0) * t;
    if (a.base.ok && b.base.ok)
        c.base = camera::lerp_pose(a.base, b.base, t, c.orbit);
    else {
        c.base.ok = false;
        c.base.pivot = {};
    }
    if (c.base.ok && c.base.pivot.distance > 0 && c.depth) c.orbit = c.base.pivot.distance;
    return c;
}

// Save the unmodified camera even when the final picture of a group never arrives.
void fg_camera(const Prep& p, CamParams& c) {
    c.grouped = g_fg.on;
    if (!g_fg.on || !p.by_index) return;
    if (p.depth_match == 2 && c.depth) ++g_fg.paired_depth;
    if (c.character_mask) ++g_fg.protected_pictures;
    if (!g_fg.current_ok || (!g_fg.current.base.ok && c.base.ok)) {
        g_fg.current = c;
        g_fg.current_ok = true;
        // Capture can pause while the game continues reporting cameras. Recover
        // only the immediately preceding token, never the latest unrelated pose.
        if ((!g_fg.prev_ok || !g_fg.prev.base.ok) && !c.direct && c.base.ok && p.cam_match == 2 &&
            g_settings.follow_game_camera && p.cam.has_index && p.cam.index == p.present_index) {
            camera::FrameCam old;
            if (camera::find(true, p.present_index - 1, old) == 2 && !old.ngx && old.qpc < p.cam.qpc &&
                !p.cam.reset && p.cam.qpc - old.qpc <= camera::sample_gap_limit(true) && std::fabs(old.vfov - p.cam.vfov) < 0.2f) {
                auto pose = camera::pose_of(old);
                if (!c.base.pivot.distance) pose.pivot = {};
                if (camera::continuous(pose, c.base, c.orbit) && c.base.t - pose.t <= camera::sample_gap_limit(true)) {
                    g_fg.prev = {};
                    g_fg.prev.base = pose;
                    g_fg.prev.pitch0 = old.pitch;
                    g_fg.prev.vfov = c.vfov;
                    if (g_settings.use_markers && old.input_marker) {
                        g_fg.prev.ref_x = old.input_x;
                        g_fg.prev.ref_y = old.input_y;
                        g_fg.prev.ref_qpc = old.input_qpc;
                        g_fg.prev.ref_lead_x = old.input_lead_x;
                        g_fg.prev.ref_lead_y = old.input_lead_y;
                    }
                    g_fg.prev_ok = true;
                    ++g_fg.recovered;
                }
            }
        }
    }
    // A later callback for the same token can repeat the constants or
    // recalibrate sensitivity. Pin the group, but keep per-picture masks,
    // tracking flags and depth, and never revive a missing or cut camera.
    const auto& real = g_fg.current;
    if (!c.direct && !real.direct && !p.cam.reset && p.cam_match == 2 && c.base.ok && real.base.ok &&
        c.base.has_index && real.base.has_index && c.base.index == p.present_index && real.base.index == p.present_index) {
        const bool use_offset = c.depth && c.base.pivot.distance > 0;
        c.base = real.base;
        if (!use_offset) c.base.pivot = {};
        else if (c.base.pivot.distance > 0) c.orbit = c.base.pivot.distance;
        c.pitch0 = real.pitch0;
        c.paired_input = real.paired_input;
        c.ref_qpc = real.ref_qpc;
        c.ref_lead_x = real.ref_lead_x;
        c.ref_lead_y = real.ref_lead_y;
        c.ref_x = real.ref_x;
        c.ref_y = real.ref_y;
        c.yaw_per_count = real.yaw_per_count;
        c.pitch_per_count = real.pitch_per_count;
    }
    if (p.generated) {
        if (g_fg.prev_ok)
            c = lerp_cam(g_fg.prev, c, p.fg_t);
        else
            ++g_fg.unmatched;
    }
}

// Report the camera used by this picture, including any FG interpolation.
CamParams picture_camera(const Prep& p, WarpStatus& st) {
    CamParams c = make_cam(p, st);
    fg_camera(p, c);
    c.generated = p.generated;
    c.picture_index = p.present_index;
    c.picture_place = g_fg.cadence.place;
    st.pivot = c.orbit;
    st.pivot_side = c.base.pivot.side * c.base.screen_sign;
    st.pivot_up = c.base.pivot.up;
    st.depth_pivot = c.depth_pivot;
    return c;
}

// With Frame Generation every picture turns to the newest input (fg_view). The game's own picture, the group's last,
// has its own camera and input. A generated one was drawn between the frame before and this one: both cameras must
// be known, continuous and a plausible interval apart, else it gets no warp until it has a reliable reference again.
// Still cache its depth, HUD and camera.
bool game_target(const Prep& p, const CamParams& c, GameTarget& target) {
    target = {};
    target.follow = g_settings.follow_game_camera && c.base.ok;
    target.move = target.follow && movement_warped() && p.depth_source != DepthSource::none &&
                  !p.unmatched_snapshot() && c.base.pos_ok && c.base.scale > 0.0f;
    if (!g_fg.on) {
        // One game frame of newer input, then the latency setting's share of the rest (see game_frame_horizon).
        target.horizon = game_frame_horizon();
        const float reach = g_settings.latency_reduction;
        target.reach = reach > 0.0f ? std::min(reach, 1.0f) : 0.0f;
        return true;
    }
    const auto& cadence = g_fg.cadence;
    auto& misses = g_fg.misses;
    const auto skip = [](uint64_t& reason) { ++reason; return false; };
    if (!p.by_index || cadence.size < 2 || cadence.place >= cadence.size) return skip(misses.cadence);
    if (!c.direct && p.cam_match == 2 && p.cam.reset) return skip(misses.cut);
    if (c.missing_subject_depth) return skip(misses.depth);
    if (!p.generated) {
        if (g_settings.follow_game_camera && !c.base.ok && (c.direct || p.cam.has_index)) return skip(misses.pose);
        if (target.follow && c.paired_input && !c.direct && c.ref_qpc == c.base.t)
            target.real = {c.ref_x, c.ref_y, c.ref_qpc, 0, 0, c.ref_lead_x, c.ref_lead_y};
        target.grouped = true;
        return true;
    }
    if (!g_fg.prev_ok || !g_fg.current_ok) return skip(misses.pose);
    const auto& a = g_fg.prev;
    const auto& b = g_fg.current;
    if (g_settings.follow_game_camera && (!a.base.ok || !b.base.ok || !c.base.ok) &&
        (a.base.ok || b.base.ok || c.direct || p.cam.has_index)) return skip(misses.pose);
    if (a.base.ok && b.base.ok && (!camera::continuous(a.base, b.base, b.orbit) ||
        std::fabs(a.vfov - b.vfov) > 0.2f)) return skip(misses.cut);
    const int64_t before = target.follow ? a.base.t : a.ref_qpc;
    const int64_t after = target.follow ? b.base.t : b.ref_qpc;
    const int64_t span = after - before;
    const bool adjacent = target.follow && !c.direct && p.cam_match == 2 &&
                          a.base.has_index && b.base.has_index && b.base.index == p.present_index &&
                          b.base.index == a.base.index + 1;
    if (before <= 0 || span < cadence.size || span > camera::sample_gap_limit(adjacent)) return skip(misses.interval);
    if (target.follow && b.paired_input && !c.direct && b.ref_qpc && b.ref_qpc == b.base.t) {
        target.real = {b.ref_x, b.ref_y, b.ref_qpc, 0, 0, b.ref_lead_x, b.ref_lead_y};
        camera::turn_between(c.base, b.base, target.real.yaw, target.real.pitch);
    }
    target.grouped = true;
    return true;
}

// The blit's root parameters: its constants, the warp's matrix buffer (the edge smear works out where the warp made
// pixels up with it) and its textures.
// For composition, the GPU checks each difference mask against the coverage limit. `turned`: the buffer's second
// block holds the cameras that place the HUD-less scene behind this picture (scene_matrix).
void set_blit_params(ID3D12GraphicsCommandList* L, uint32_t view, uint32_t convert, uint32_t w, uint32_t h, ID3D12Resource* matrix,
                     D3D12_GPU_DESCRIPTOR_HANDLE table, bool hud_limit = true, uint32_t mask_slot = 0, bool previous = false,
                     bool protect_repeats = false, bool blend_ui = false, bool layer_paired = false,
                     bool streamline_alpha = false, bool generated = false, bool turned = false) {
    struct {
        uint32_t view, convert;
        float w, h, strength;
        uint32_t max_hud_pixels, slot, mask_flags;
    } c{view, convert, float(w), float(h), std::clamp(g_settings.edge_blur, 0.0f, 2.0f),
        hud_limit ? uint32_t(w * h * std::clamp(g_settings.hud_max_coverage, 0.0f, 1.0f)) : 0xFFFFFFFFu, mask_slot,
        uint32_t(previous) | (protect_repeats ? 2u : 0u) | (blend_ui ? 4u : 0u) | (layer_paired ? 8u : 0u) |
        (streamline_alpha ? 16u : 0u) | (streamline_alpha && typed_format(g_frame.format) == kWarpFormat ? 32u : 0u) |
        (generated ? 64u : 0u) | (turned ? 128u : 0u)};
    L->SetGraphicsRoot32BitConstants(0, 8, &c, 0);
    L->SetGraphicsRootConstantBufferView(1, matrix->GetGPUVirtualAddress() + (turned ? kMatrixBytes : 0));
    L->SetGraphicsRootDescriptorTable(2, table);
}

// The HUD-less scene is a rendered frame's: during a turn, a generated picture (or one that has to use the frame
// before's) shows another view. The cameras from this picture to that frame, for its distant scenery; false when
// they are the same, unknown, or a cut apart.
bool scene_matrix(const Prep& p, const CamParams& c, float (&out)[32]) {
    if (!p.sl_has_index || !c.base.ok) return false;
    const auto has_scene = [&](bool ok, const CamParams& k) {
        return ok && k.base.ok && k.base.has_index && k.base.index == p.sl_index;
    };
    const camera::Pose* scene = has_scene(g_fg.current_ok, g_fg.current) ? &g_fg.current.base :
                                has_scene(g_fg.prev_ok, g_fg.prev) ? &g_fg.prev.base : nullptr;
    if (!scene) return false;
    View v;
    camera::turn_between(c.base, *scene, v.yaw, v.pitch);
    const float turn = std::max(std::fabs(v.yaw), std::fabs(v.pitch));
    if (!(turn > 1e-5f && turn < 0.4f)) return false;
    CamParams still = c;
    still.extra_yaw = 0.0f;
    build_matrix(out, still, v);
    return finite_matrix(out);
}

// The two coverage counts must survive. Only reset the three words used
// to match old and new glyphs. No CPU readback or presenter dependency.
void match_hud(const Prep& p, Frame& f, DXGI_FORMAT typed) {
    auto* L = p.L;
    auto* count = f.mask_count.Get();
    const UINT at = p.base + kMatchSrv;
    write_srv(at, f.last_ui.Get(), kMaskFormat);
    write_srv(at + 1, f.previous_layer.Get(), kWarpFormat);
    write_srv(at + 2, f.bb_copy.Get(), typed);
    write_uav_raw(p.base + kMatchUav, count, kStatsBytes);
    if (p.hud_measured)
        barrier(L, count, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    L->CopyBufferRegion(count, 8, g_dev.zeros.Get(), 0, 12);
    barrier(L, count, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    L->SetPipelineState(g_dev.pso_match_hud.Get());
    const UINT size[] = {p.w, p.h};
    L->SetComputeRoot32BitConstants(0, 2, size, 0);
    L->SetComputeRootDescriptorTable(1, gpu_at(at));
    L->SetComputeRootDescriptorTable(2, gpu_at(p.base + kMatchUav));
    L->Dispatch((p.w + 15) / 16, (p.h + 15) / 16, 1);
    barrier(L, count, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ++g_fg.hud_comparisons;
}

// Extract each picture's UI and replace only the covered pixels with the cached scene.
// (Based on chasmlol's reflex2-framewarp-reshade, MIT.)
bool record_compose(Prep& p, ID3D12Resource* color_target, ID3D12Resource* ui_target, D3D12_RESOURCE_STATES color_rest,
                    const CamParams* cam = nullptr) {
    Frame& f = g_frame;
    if (!p.hud_used || !color_target || !ui_target || !p.hudless || !f.last_ui || !f.mask_count) return false;
    if (!(color_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        !(ui_target->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return false;
    const DXGI_FORMAT typed = typed_format(f.format);
    if (g_dev.compose_format != typed) {
        g_dev.pso_compose = make_compose_pso(typed);
        g_dev.compose_format = typed;
    }
    if (!g_dev.pso_compose) return false;
    ID3D12GraphicsCommandList* L = p.L;
    const UINT table = p.base + kComposeSrv;
    write_srv(table, f.bb_copy.Get(), typed);
    write_srv(table + 1, p.hudless, typed);
    write_srv(table + 2, f.layer_valid ? f.fg_layer.Get() : f.last_ui.Get(), f.layer_valid ? kFgLayerFormat : kMaskFormat);
    D3D12_SHADER_RESOURCE_VIEW_DESC count{};
    count.Format = DXGI_FORMAT_R32_UINT;
    count.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    count.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    count.Buffer.NumElements = 5;
    g_dev.dev->CreateShaderResourceView(f.mask_count.Get(), &count, cpu_at(table + 3));
    // Check continuity when accepting a group. Do not age out its fallback
    // halfway through the same uninterrupted sequence of generated pictures.
    const bool previous = f.previous_ok && p.hud_match == 2 && uint32_t(p.present_index - f.previous_index) <= kFgReuse &&
        (!f.native_ui || (f.streamline_alpha && g_dev.pso_match_hud && p.generated && !p.cam.reset && f.mask_index == p.present_index &&
                          f.previous_index + 1 == p.present_index));
    auto* prior = f.streamline_alpha ? f.previous_layer.Get() : f.previous_ui.Get();
    write_srv(table + 4, previous ? prior : nullptr, f.streamline_alpha ? kWarpFormat : kMaskFormat);
    if (previous && f.streamline_alpha) match_hud(p, f, typed);
    const UINT r0 = UINT(kSlots + kPSlots) + UINT(p.slot_index) * 2;
    const D3D12_CPU_DESCRIPTOR_HANDLE rtv[2] = {rtv_at(r0), rtv_at(r0 + 1)};
    D3D12_RENDER_TARGET_VIEW_DESC rd{};
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rd.Format = typed;
    g_dev.dev->CreateRenderTargetView(color_target, &rd, rtv[0]);
    rd.Format = kWarpFormat;
    g_dev.dev->CreateRenderTargetView(ui_target, &rd, rtv[1]);
    {
        D3D12_RESOURCE_BARRIER b[] = {transition(color_target, color_rest, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(ui_target, kAllSrv, D3D12_RESOURCE_STATE_RENDER_TARGET),
                                      transition(f.bb_copy.Get(), kNpsr, kAllSrv), transition(p.hudless, kNpsr, kAllSrv)};
        L->ResourceBarrier(4, b);
    }
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    L->SetDescriptorHeaps(1, heaps);
    L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
    L->SetPipelineState(g_dev.pso_compose.Get());
    L->OMSetRenderTargets(2, rtv, FALSE, nullptr);
    const D3D12_VIEWPORT vp{0.0f, 0.0f, float(p.w), float(p.h), 0.0f, 1.0f};
    const D3D12_RECT sc{0, 0, LONG(p.w), LONG(p.h)};
    L->RSSetViewports(1, &vp);
    L->RSSetScissorRects(1, &sc);
    L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    // The game's own UI alpha marks its UI, however much of the screen that is (a menu opening: it stays in place
    // until the menu check pauses Frame Warp). A difference mask that large compared the wrong pictures.
    float scene[32];
    const bool turned = cam && f.layer_valid && scene_matrix(p, *cam, scene);
    if (turned) store_matrix(p.slot->matrix_ptr + kMatrixBytes / sizeof(float), scene);
    set_blit_params(L, 0, 0, p.w, p.h, p.slot->matrix.Get(), gpu_at(table), !f.native_ui, f.mask_slot, previous,
                    g_overlay_mode, p.blend_ui, f.layer_paired, f.streamline_alpha, p.generated, turned);
    L->DrawInstanced(3, 1, 0, 0);
    {
        D3D12_RESOURCE_BARRIER a[] = {transition(color_target, D3D12_RESOURCE_STATE_RENDER_TARGET, color_rest),
                                      transition(ui_target, D3D12_RESOURCE_STATE_RENDER_TARGET, kAllSrv),
                                      transition(f.bb_copy.Get(), kAllSrv, kNpsr), transition(p.hudless, kAllSrv, kNpsr)};
        L->ResourceBarrier(4, a);
    }
    // Only the end of a complete group is a colour reference. Earlier
    // pictures may have used UI from either side of the interval.
    if (f.streamline_alpha && g_dev.pso_match_hud && g_fg.cadence.original() && f.mask_index == p.present_index && p.hud_match == 2) {
        if (!f.previous_layer)
            f.previous_layer = make_texture(p.w, p.h, kWarpFormat, D3D12_RESOURCE_FLAG_NONE, kAllSrv, L"Reflex2Warp previous HUD layer");
        if (f.previous_layer) {
            record_copy(L, ui_target, kAllSrv, f.previous_layer.Get(), nullptr, kAllSrv);
            f.render_index = p.present_index;
            f.render_ok = true;
        }
    }
    ++g_fg.composed;
    if (p.hud_source == HudSource::dlssg) ++g_fg.input_composed;
    if (f.layer_valid) ++(f.layer_paired ? g_fg.layer_paired : g_fg.layer_alpha);
    if (f.mask_index != p.present_index) ++g_fg.reused;
    return true;
}

struct OwnCommands {
    OwnCommands() { t_own_commands = true; }
    ~OwnCommands() { t_own_commands = false; }
};

// Estimate the rotation at the centre of a distant image. Never count a tiny
// change in the input matrix as evidence that a whole pixel moved on screen.
struct DirectTurns : TurnStats {
    View last;
    void record(const View& view, bool first, float focal, const CamParams* camera = nullptr) {
        ++count;
        live_mouse += view.live_mouse;
        // Subtract the curved path around a stationary subject before measuring travel.
        View travel = view;
        const bool measure = camera && camera->ue4 && camera->orbit >= kThirdPersonPivot;
        if (measure && view.valid) {
            add_orbit(*camera, view.yaw, view.pitch, 0, 0, travel.eye);
            for (float& x : travel.eye) x /= camera->orbit;
            peak_move = std::max(peak_move, std::hypot(travel.eye[0], travel.eye[1], travel.eye[2]));
        }
        if (!first) {
            ++extra;
            if (last.valid && view.valid &&
                std::hypot(view.yaw - last.yaw, view.pitch - last.pitch) * focal >= 0.25f) ++changed;
            if (last.valid && view.valid && measure &&
                std::hypot(travel.eye[0] - last.eye[0], travel.eye[1] - last.eye[1], travel.eye[2] - last.eye[2]) * focal >= 0.25f)
                ++moved;
        }
        if (view.valid) {
            const float angle = std::hypot(view.yaw, view.pitch);
            if (angle * focal >= 0.25f) ++active;
            peak = std::max(peak, angle * 57.2957795f);
            peak_px = std::max(peak_px, angle * focal);
        } else ++missing;
        last = travel;
    }

    void publish_turns(bool own) {
        if (!count) return;
        {
            std::lock_guard<std::mutex> lock(g_pres_status_mutex);
            (own ? g_own_turns : g_game_turns) = *this;
        }
        const View saved = last;
        *this = {};
        last = saved;
    }
};

float focal_pixels(const CamParams& c, uint32_t h) {
    return float(h) * 0.5f / std::tan(c.vfov * 0.5f);
}

void record_game_turn(const View& v, const CamParams& c, uint32_t h, uint64_t frame) {
    static DirectTurns turns;
    static int64_t start = 0, last_log = 0;
    static uint64_t next = 0;
    const int64_t now = qpc_now();
    if (frame != next || !start) {
        turns = {};
        start = now;
    }
    next = frame + 1;
    turns.record(v, true, focal_pixels(c, h));
    if (now - start < qpc_freq()) return;
    if (ms_since(last_log) >= 3000.0) {
        logf(Log::info, "direct DLSS in-game: %d/%d turns >= 0.25 px at submission, peak %.3f deg (~%.2f px), %d missing views",
             turns.active, turns.count, turns.peak, turns.peak_px, turns.missing);
        last_log = now;
    }
    turns.publish_turns(false);
    start = now;
}

// Hold the original for a short dropout after a usable DLSS-G pair. Never
// keep a game that supplies no UI data waiting for a mask indefinitely.
bool fg_hud_gap(const Prep& p) {
    return g_fg.on && !p.hud_used && g_settings.hud_enable && g_settings.hud_streamline &&
           g_frame.fg_input_time && ms_since(g_frame.fg_input_time) <= kDifferenceLifetimeMs;
}

// Warp in the game's frames: the frame is warped once and written back into the game's back buffer.
void warp_in_band(reshade::api::command_queue* queue, ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    auto* native_queue = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    if (!present_queue_ready(native_queue, st)) return;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    const uint32_t w = uint32_t(bbd.Width), h = bbd.Height;
    st.width = w;
    st.height = h;
    if (!ensure_frame(w, h, bbd.Format) || !ensure_inband_textures() || !ensure_blit_pso(bbd.Format)) {
        std::snprintf(st.state, sizeof(st.state), "could not create the frame textures (see ReShade.log)");
        return;
    }
    const int64_t t0 = qpc_now();
    OwnCommands own;
    Prep p;
    p.frame = frame;
    p.bb = bb;
    p.w = w;
    p.h = h;
    if (!begin_frame(p, st)) return;
    Slot& s = *p.slot;
    ID3D12GraphicsCommandList* L = p.L;
    if (!ensure_latewarp(L, w, h, &wait_idle)) {
        L->Close();
        std::snprintf(st.state, sizeof(st.state), "Frame Warp is not available: %s", g_lw.status);
        return;
    }
    if (g_fg.on) {
        g_fg_in_game.store(qpc_now(), std::memory_order_release);
        // The GPU's clock against QPC drifts a little: calibrated again every second.
        if (!g_dev.ts_cpu || qpc_now() - int64_t(g_dev.ts_cpu) >= qpc_freq()) {
            uint64_t gpu = 0, cpu = 0;
            if (!g_dev.ts_freq) native_queue->GetTimestampFrequency(&g_dev.ts_freq);
            if (g_dev.ts_freq && SUCCEEDED(native_queue->GetClockCalibration(&gpu, &cpu))) {
                g_dev.ts_gpu = gpu;
                g_dev.ts_cpu = cpu;
            }
        }
    }
    const auto stamp = [&](UINT i) {
        if (g_dev.ts_heap) L->EndQuery(g_dev.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(p.slot_index) * kStamps + i);
    };
    stamp(0);
    Frame& f = g_frame;
    record_common(p, f.ui.Get(), f.mask.Get(), f.depth.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    CamParams cam = picture_camera(p, st);
    GameTarget target;
    const bool timed = game_target(p, cam, target);
    if (!timed) ++g_fg.untimed;
    if (target.grouped) target.earlier = fg_earlier(g_fg.cadence, g_fg.group_timing);
    const bool composed = g_fg.on && record_compose(p, f.gen.Get(), f.ui.Get(), kNpsr, &cam);
    if (g_fg.on && !composed) p.hud_used = cam.blend_ui = false;
    if (g_fg.on && g_settings.hud_enable && !p.hud_used) ++g_fg.bare;
    write_srv(p.base + kBlitSrv + 0, f.out.Get(), kWarpFormat);
    write_srv(p.base + kBlitSrv + 1, p.hud_used ? f.ui.Get() : nullptr, p.hud_used ? kWarpFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
    write_srv(p.base + kBlitSrv + 2, p.masked ? f.mask.Get() : nullptr, kMaskFormat);

    // Frame Warp.
    WarpInputs in;
    in.out = f.out.Get();
    in.hudless = composed ? f.gen.Get() : p.hud_used ? p.hudless : f.bb_copy.Get();
    in.ui = p.hud_used && !cam.blend_ui ? f.ui.Get() : nullptr;
    in.depth = f.depth.Get();
    in.mask = p.masked ? f.mask.Get() : nullptr;
    in.matrix = s.matrix.Get();
    in.w = w;
    in.h = h;
    const bool big_ui = frame < g_big_ui_until;  // a menu or another large UI: the frame as the game drew it
    st.hud_guarded = !big_ui && fg_hud_gap(p);
    const bool can_warp = !big_ui && !st.hud_guarded && timed;
    View submitted;
    if (can_warp) {
        const int64_t now = qpc_now();
        // (The aim moves on until the GPU runs the warp: never final when it is recorded.)
        in.route = select_route(cam, h, frame, now, false, [&] {
            int64_t x, y;
            g_input.read(x, y);
            submitted = game_view(now, cam, target, x, y);
            return submitted;
        });
    }
    stamp(1);
    const bool warped = can_warp && evaluate_latewarp(L, in);
    st.movement_warped = warped && target.move;
    const bool clean = warped && in.route == WarpRoute::clean;

    // The warped picture into the back buffer.
    if (warped) {
        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);  // NGX replaced them
        L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        L->SetPipelineState(g_dev.pso_blit.Get());
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(UINT(p.slot_index));
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = f.format;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_dev.dev->CreateRenderTargetView(bb, &rd, rtv);
        L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_VIEWPORT vp{0.0f, 0.0f, float(w), float(h), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
        L->RSSetViewports(1, &vp);
        L->RSSetScissorRects(1, &sc);
        L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        uint32_t view = uint32_t(g_settings.debug_view);
        if ((view == 1 && !p.hud_used) || (view == 2 && !p.masked)) view = 0;
        set_blit_params(L, view, 0, w, h, s.matrix.Get(), gpu_at(p.base + kBlitSrv), true, 0, false, false, cam.blend_ui);
        L->DrawInstanced(3, 1, 0, 0);
        barrier(L, f.out.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    }
    barrier(L, bb, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
    if (g_fg.on && g_dev.ts_heap && (g_dev.ts_freq || SUCCEEDED(native_queue->GetTimestampFrequency(&g_dev.ts_freq))) && g_dev.ts_freq) {
        const UINT first = UINT(p.slot_index) * kStamps;
        stamp(2);
        L->ResolveQueryData(g_dev.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, kStamps, g_dev.ts_readback.Get(), first * sizeof(uint64_t));
        s.timed = true;
    }
    if (FAILED(L->Close())) {
        g_frame.depth_ok = g_frame.character_ok = false;
        s.stats_pending = s.timed = false;
        s.probe_qpc = 0;
        std::snprintf(st.state, sizeof(st.state), "could not close the command list");
        return;
    }

    // Submit on the present queue, after anything ReShade still has queued. (The blit's edge smear reads the slot's
    // matrix buffer: after a clean pass it holds that pass's view and stays as it is.)
    queue->flush_immediate_command_list();
    int64_t show_due = 0;
    if (g_fg.on) {
        auto& pace = g_fg.pace;
        if (g_settings.show_evenly) {
            pace.step(fg_gap(g_fg.cadence, g_fg.group_timing), qpc_freq());
            if (pace.show > 0) show_due = t0 + pace.show;
        } else {
            pace.read = pace.show = 0;
        }
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.show.read_due = pace.read > 0 ? t0 + pace.read : 0;
    }
    bool view_ok = clean;
    if (clean) {
        store_matrix(s.matrix_ptr, g_lw.fixed.matrix);
        const auto at = qpc_now();
        if (g_ahead.follows && !cam.hold_picture) g_ahead.able = at;
        ahead_frame(cam, submitted, at, target.grouped ? target.earlier : at - horizon_aim(target, cam.ref_qpc, at));
    } else if (warped) {
        int64_t x, y;
        g_input.read(x, y);
        const int64_t now = qpc_now();
        submitted = game_view(now, cam, target, x, y);
        view_ok = write_matrix_view(s.matrix_ptr, cam, submitted);
        bool gated = false;
        if (view_ok && submitted.fg_mouse) {
            gated = arm_fg_mouse(native_queue, s, cam, target, submitted);
            if (!gated) ++g_fg_mouse_fallback;
        }
        if (target.grouped && !gated) ahead_frame(cam, submitted, now, target.earlier);
        if (!target.grouped) {
            std::lock_guard<std::mutex> lock(s.cam_mutex);
            s.ahead_view = submitted;
            s.ahead_time = now;
            s.ahead_lag = now - horizon_aim(target, cam.ref_qpc, now);
        }
    }
    ID3D12CommandList* lists[] = {s.exec};
    native_queue->ExecuteCommandLists(1, lists);
    if (!signal_present(native_queue, st)) return;
    if (g_fg.on) time_picture(native_queue, s, p.generated, t0, show_due);
    if (!warped) g_view_trace.add(cam, {}, qpc_now(), false);
    if (warped) g_lw.routes.submitted(in.route, frame, qpc_now());
    if (warped && cam.direct && g_settings.follow_game_camera) record_game_turn(submitted, cam, h, frame);
    {
        std::lock_guard<std::mutex> lock(s.cam_mutex);
        s.fence_value = g_dev.fence_next;
        if (!target.grouped) {
            s.cam = cam;
            s.target = target;
            s.active = warped && !clean;
        }
    }

    st.record_ms = qpc_ms(qpc_now() - t0);
    PictureWarp picture;
    picture.submitted(cam, view_ok);
    st.warping = picture.counted;
    st.hud_source = p.hud_used ? p.hud_source : HudSource::none;
    if (g_fg.on && !big_ui) {
        g_fg.window.record(qpc_now(), g_fg.cadence, picture.counted, p.hud_used, p.fg_depth_bridge);
        st.fg_active = warped || !can_warp;  // failures and pauses always use their immediate message
    }
    if (warped && !picture.counted) {
        std::snprintf(st.state, sizeof(st.state), "showing the original picture while waiting for a valid camera");
    } else if (warped) {
        if (p.hud_used)
            std::snprintf(st.state, sizeof(st.state), "warping, HUD kept in place (%s)", hud_source_name(p.hud_source));
        else if (p.hud_measured)
            std::snprintf(st.state, sizeof(st.state), "warping everything: the HUD-less picture covered too much of the screen");
        else
            std::snprintf(st.state, sizeof(st.state), "warping everything (no HUD-less picture this frame)");
    } else if (big_ui) {
        std::snprintf(st.state, sizeof(st.state), "paused: a menu or another large UI covers %.0f%% of the screen", g_last_coverage * 100.0f);
    } else if (st.hud_guarded) {
        std::snprintf(st.state, sizeof(st.state), "showing the original picture while waiting for the DLSS-G UI mask");
    } else if (!timed) {
        std::snprintf(st.state, sizeof(st.state), "unwarped picture while waiting for matching frame generation timing");
    } else {
        std::snprintf(st.state, sizeof(st.state), "Frame Warp failed: %s", g_lw.status);
    }
}

// The capture can outlive the frame group. Withhold correction for this picture
// (including every repeat) when a normally available HUD source drops out.
// Games without a HUD-less source and users who disable it keep whole-frame warp.
bool protect_unmasked_picture(const Prep& p, CamParams& cam) {
    if (!cam.grouped || p.hud_used || !g_settings.hud_enable || !g_settings.hud_streamline) return false;
    // The first transient tag can precede the first FG evaluation. Give it one
    // short start-up window, without pausing games with permanently unusable tags.
    if (!p.hudless && ms_since(g_frame.color_time) > kDifferenceLifetimeMs &&
        (ms_since(g_fg.started) > kDifferenceLifetimeMs || ms_since(hooks::g_info.sl_hudless_qpc.load()) > kDifferenceLifetimeMs))
        return false;
    cam.refresh = {};
    cam.extra_yaw = 0;
    return true;
}

// A set is published only after its ready fence is issued. Copy into that
// set's own buffer, so accessing motion never waits for the next game frame.
void record_motion_samples(const Prep& p, Set& s) {
    s.has_flow = false;
    if (!p.flow || p.depth_source != DepthSource::dlss) return;
    if (!s.flow_readback) s.flow_readback = make_buffer(kFlowBytes, D3D12_HEAP_TYPE_READBACK,
        D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp background motion readback");
    if (!s.flow_readback) return;
    p.slot->held[7] = p.flow;
    p.L->CopyBufferRegion(s.flow_readback.Get(), 0, p.flow.Get(), 0, kFlowBytes);
    s.has_flow = true;
}

View read_background(ID3D12Resource* data, const CamParams& c) {
    if (!data || !c.relative_depth || c.hold_picture) return {};
    void* ptr = nullptr;
    const D3D12_RANGE range{0, kFlowBytes}, no_write{};
    if (FAILED(data->Map(0, &range, &ptr))) return {};
    const View v = background_turn(c, static_cast<const FlowSample*>(ptr), c.inverted_depth);
    data->Unmap(0, &no_write);
    return v;
}

// Own presentation: the finished frame, HUD layer and mask go into a set for the presenter.
void capture_for_presenter(reshade::api::command_queue* queue, ID3D12Resource* bb, uint64_t frame, WarpStatus& st) {
    auto* native_queue = reinterpret_cast<ID3D12CommandQueue*>(queue->get_native());
    if (!g_dev.fence || !present_queue_ready(native_queue, st)) return;
    // A covered game window can lose Present throttling. Bound the backlog
    // before recording commands or taking the shared picture lock.
    static int64_t hold_ticks = 0;
    static unsigned hold_frames = 0, offsets = 0, captures = 0;
    if (!g_fg.on && g_pres_shown.load() && g_dev.fence_next > 0 && g_dev.fence_queue == native_queue) {
        const int64_t start = qpc_now();
        const bool ready = wait_fence(g_dev.fence.Get(), g_dev.fence_event, g_dev.fence_next, 50);
        hold_ticks += qpc_now() - start;
        ++hold_frames;
        // A timeout lets the game proceed. Device removal cancels capture.
        if (!ready && !present_queue_ready(native_queue, st)) return;
    }
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    const uint32_t w = uint32_t(bbd.Width), h = bbd.Height;
    st.width = w;
    st.height = h;
    if (!ensure_frame(w, h, bbd.Format) || !ensure_sets()) {
        hide_overlay("could not create the frame textures");
        std::snprintf(st.state, sizeof(st.state), "could not create the frame textures (see ReShade.log)");
        return;
    }
    const int64_t t0 = qpc_now();
    OwnCommands own;
    Prep p;
    p.frame = frame;
    p.bb = bb;
    p.w = w;
    p.h = h;
    if (!begin_frame(p, st)) return;
    Slot& s = *p.slot;

    // The set to write. The presenter shows the newest set the GPU has finished: that one and the one it shows
    // stay. Without a frame cap the game runs a few frames ahead of the GPU, so the sets the GPU has not finished
    // yet stay too, unless no other is left: then the newest of them gives way (that frame is dropped, the older
    // ones still arrive in order).
    int wi = -1;
    uint64_t wait_value = 0;
    {
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        Set* sets = g_frame.sets;
        const uint64_t done = g_dev.fence->GetCompletedValue();
        int newest_done = -1;
        for (int i = 0; i < kSets; ++i)
            if (sets[i].seq && done >= sets[i].ready && (newest_done < 0 || sets[i].seq > sets[newest_done].seq)) newest_done = i;
        int spare = -1, pending = -1;
        for (int i = 0; i < kSets; ++i) {
            if (i == g_pub.reading || i == newest_done) continue;
            if (!sets[i].seq || done >= sets[i].ready) {
                if (spare < 0 || sets[i].seq < sets[spare].seq) spare = i;
            } else if (pending < 0 || sets[i].seq > sets[pending].seq) {
                pending = i;
            }
        }
        wi = spare >= 0 ? spare : pending;
        if (wi >= 0) {
            wait_value = sets[wi].last_read;
            sets[wi].seq = 0;  // the presenter leaves it alone while it is rewritten
        }
    }
    if (wi < 0) {  // (kSets > 2: not reached)
        p.L->Close();
        std::snprintf(st.state, sizeof(st.state), "no free frame set");
        return;
    }
    Set& W = g_frame.sets[wi];
    record_common(p, W.ui.Get(), W.mask.Get(), W.depth.Get(), D3D12_RESOURCE_STATE_PRESENT);
    record_motion_samples(p, W);
    st.background_motion = W.has_flow;
    CamParams cam = picture_camera(p, st);
    // (A picture DLSS Frame Generation made: what Latewarp moves and its HUD layer are put together, see record_compose.)
    if (!(g_fg.on && record_compose(p, W.color.Get(), W.ui.Get(), kNpsr, &cam))) {
        if (g_fg.on) p.hud_used = cam.blend_ui = false;
        record_copy(p.L, p.hud_used ? p.hudless : g_frame.bb_copy.Get(), kNpsr, W.color.Get());
    }
    if (FAILED(p.L->Close())) {
        g_frame.depth_ok = g_frame.character_ok = false;
        s.stats_pending = false;
        s.probe_qpc = 0;
        std::snprintf(st.state, sizeof(st.state), "could not close the command list");
        return;
    }
    const bool keep_picture = protect_unmasked_picture(p, cam);
    st.hud_guarded = keep_picture;
    if (keep_picture) {
        ++g_fg.unwarped;
    } else if (cam.grouped) {
        if (g_settings.hud_enable && !p.hud_used) ++g_fg.bare;
        if (!game_target(p, cam, cam.refresh)) {
            cam.refresh = {};
            ++g_fg.untimed;
        }
        st.movement_warped = cam.refresh.move;
    }

    queue->flush_immediate_command_list();
    // The presenter's GPU work may still read the set (short; normally long finished).
    if (wait_value) {
        ComPtr<ID3D12Fence> pres_fence;
        {
            std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
            if (g_pres.ready.load()) pres_fence = g_pres.fence;
        }
        if (pres_fence && pres_fence->GetCompletedValue() < wait_value && FAILED(native_queue->Wait(pres_fence.Get(), wait_value))) {
            g_frame.depth_ok = g_frame.character_ok = false;
            s.stats_pending = false;
            s.probe_qpc = 0;
            std::snprintf(st.state, sizeof(st.state), "could not wait for the presenter");
            return;
        }
    }
    ID3D12CommandList* lists[] = {s.exec};
    native_queue->ExecuteCommandLists(1, lists);
    if (!signal_present(native_queue, st)) return;
    const uint64_t value = g_dev.fence_next;
    s.fence_value = value;
    {
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        W.ready = value;
        W.cam = cam;
        W.hud = p.hud_used;
        W.masked = p.masked;
        W.frame = frame;
        W.seq = ++g_pub.seq;
        g_pub.latest = wi;
        g_pub.grouped = cam.grouped;
        g_pub.queued_frames = g_settings.present_queued_frames;
        if (frame < g_big_ui_until) {  // (still captured and measured: shown again once the large UI is gone)
            g_pub.wanted_until = 0;
            g_pub.discard_through = g_pub.seq;
            std::snprintf(g_pub.hide_reason, sizeof(g_pub.hide_reason), "a menu or another large UI covers %.0f%% of the screen",
                          g_last_coverage * 100.0f);
        } else {
            g_pub.wanted_until = qpc_now() + qpc_freq();  // hidden after a second without frames
            g_pub.hide_reason[0] = 0;
        }
    }
    if (g_pres_wake) SetEvent(g_pres_wake);

    st.record_ms = qpc_ms(qpc_now() - t0);
    st.warping = g_pres_shown.load();
    st.hud_source = p.hud_used ? p.hud_source : HudSource::none;
    if (g_fg.on && frame >= g_big_ui_until)
        g_fg.window.record(qpc_now(), g_fg.cadence, cam.refresh.grouped, p.hud_used, p.fg_depth_bridge);

    // How many of the game's frames get shown: 5 s after the overlay appears, then every minute.
    static int64_t next_report = 0, mouse_start = 0, mouse_count = 0;
    static bool local_mouse = false;
    ++captures;
    if (cam.base.pivot.distance > 0) ++offsets;
    if (!next_report || local_mouse != g_input.in_process_active()) {
        local_mouse = g_input.in_process_active();
        mouse_start = qpc_now();
        mouse_count = g_input.events();
    }
    if (!g_pres_shown.load()) {
        next_report = 0;
        hold_ticks = hold_frames = offsets = captures = 0;
    } else if (!next_report) {
        next_report = qpc_now() + 5 * qpc_freq();
    } else if (qpc_now() >= next_report) {
        const int64_t now = qpc_now(), events = g_input.events();
        const double rate = double(events - mouse_count) * qpc_freq() / std::max<int64_t>(1, now - mouse_start);
        mouse_count = events;
        mouse_start = now;
        logf(Log::info,
             "own presentation: game %.0f fps, %.0f pictures/s received, %.0f used, %.0f warps/s submitted, %.0f%% of them late; the "
             "presenter's GPU work starts %.1f ms after it is submitted (90%%: %.1f ms) and takes %.2f ms; target queue limit %d; "
             "mean hold-back %.2f ms; off-axis pivot %u/%u pictures, mouse source %s, mouse events/s %.1f, "
             "measured sens_yaw %.5f deg/count, camera lag %.2f ms",
             g_game_fps.load(), g_picture_fps, g_pres_new_fps.load(), g_pres_fps.load(), g_pres_late.load() * 100.0f, g_pres_gpu_wait.load(),
             g_pres_gpu_wait_hi.load(), g_pres_gpu_work.load(), g_pres_queued.load(),
             hold_frames ? qpc_ms(hold_ticks) / hold_frames : 0.0, offsets, captures, local_mouse ? "in-process" : "helper",
             rate, camera::measured().yaw, qpc_ms(g_cam_delay.load()));
        hold_ticks = hold_frames = offsets = captures = 0;
        next_report = qpc_now() + 60 * qpc_freq();
    }
    const char* hud = keep_picture ? "showing this picture unwarped while waiting for HUD data"
                      : p.hud_used ? hud_source_name(p.hud_source)
                      : p.hud_measured ? "not kept in place: the HUD-less picture covered too much of the screen"
                                       : "not kept in place: no HUD-less picture this frame";
    if (frame < g_big_ui_until)
        std::snprintf(st.state, sizeof(st.state), "paused: a menu or another large UI covers %.0f%% of the screen", g_last_coverage * 100.0f);
    else if (g_pres_shown.load())
        std::snprintf(st.state, sizeof(st.state), "submitting %.0f warped frames/s (game %.0f fps); HUD: %s", g_pres_fps.load(), g_game_fps.load(),
                      hud);
    else
        std::snprintf(st.state, sizeof(st.state), "frames captured; the overlay is not shown yet (see the presenter line)");
}

// ----------------------------------------------------------------------------------------------------
// Presenter thread: warps the newest captured frame for every display refresh and shows it.
// ----------------------------------------------------------------------------------------------------

void release_presenter() {
    wait_pres_idle();
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    g_pres.ready = false;
    for (PSlot& s : g_pres.slots) {
        s.active = false;
        if (s.matrix && s.matrix_ptr) s.matrix->Unmap(0, nullptr);
        s.matrix_ptr = nullptr;
        s.matrix.Reset();
        s.list.Reset();
        s.allocator.Reset();
        s.exec = nullptr;
        for (auto& h : s.held) h.Reset();
        s.fence_value = 0;
        s.target = 0;
        s.timed = false;
    }
    g_pres.ts_heap.Reset();
    g_pres.ts_readback.Reset();
    g_pres.ts_freq = 0;
    g_pres.low_latency = false;
    g_pres.out.Reset();
    g_pres.out_w = g_pres.out_h = 0;
    g_pres.pso.Reset();
    g_pres.pso_format = DXGI_FORMAT_UNKNOWN;
    g_pres.fence.Reset();
    if (g_pres.fence_event) CloseHandle(g_pres.fence_event);
    g_pres.fence_event = nullptr;
    g_pres.fence_next = 0;
    g_pres.queue.Reset();
    g_pres.next = 0;
}

// Global-realtime GPU queues need the "increase scheduling priority" privilege, which only a process run as
// administrator has (disabled until enabled).
bool enable_priority_privilege() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return false;
    TOKEN_PRIVILEGES tp{};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    bool ok = LookupPrivilegeValueW(nullptr, SE_INC_BASE_PRIORITY_NAME, &tp.Privileges[0].Luid) != FALSE;
    if (ok) ok = AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr) != FALSE && GetLastError() == ERROR_SUCCESS;
    CloseHandle(token);
    return ok;
}

// NvAPI_D3D12_NotifyOutOfBandCommandQueue: the presenter's queue renders and presents outside the game's frame
// cadence (as DLSS Frame Generation's does), so the driver's Reflex pacing does not count its work and presents
// as the game's.
const char* notify_out_of_band(ID3D12CommandQueue* queue) {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    auto query = nvapi ? reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    auto notify = query ? reinterpret_cast<int (*)(ID3D12CommandQueue*, int)>(query(0x03D6E8CBu)) : nullptr;
    if (!notify) return "not available";
    if (notify(queue, 3 /* OUT_OF_BAND_RENDER_PRESENT */) == 0) return "on (render and present)";
    if (notify(queue, 0 /* OUT_OF_BAND_RENDER */) == 0) return "on (render)";
    return "refused by the driver";
}

// NvAPI_D3D12_SetCreateCommandQueueLowLatencyHint (a reserved call, R530+): the next command queue created on the
// device gets the driver's low-latency scheduling, as DLSS Frame Generation's queues do.
bool low_latency_hint(ID3D12Device* device) {
    HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    auto query = nvapi ? reinterpret_cast<void* (*)(uint32_t)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    auto hint = query ? reinterpret_cast<int (*)(ID3D12Device*)>(query(0x548C224Fu)) : nullptr;
    if (!hint) return false;
    __try {
        return hint(device) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Use the monitor containing the game. Submission intervals are no longer
// synchronized to scanout and must never feed back into the automatic cap.
int64_t refresh_period(HMONITOR monitor) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    DEVMODEW mode{};
    mode.dmSize = sizeof(mode);
    if (monitor && GetMonitorInfoW(monitor, &info) && EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) &&
        mode.dmDisplayFrequency >= 20 && mode.dmDisplayFrequency <= 2000)
        return (qpc_freq() + mode.dmDisplayFrequency / 2) / mode.dmDisplayFrequency;
    return qpc_freq() / 60;
}

bool init_presenter(char* why, size_t why_size) {
    if (g_pres.ready.load()) return true;
    HRESULT hr;
    const auto fail = [&](const char* what, HRESULT code) {
        std::snprintf(why, why_size, "%s failed (0x%08X)", what, unsigned(code));
        release_presenter();
        return false;
    };
    // A native queue: ReShade leaves it and the overlay's swap chain alone. As high a priority as Windows allows,
    // and (optionally) NVIDIA's low-latency queue hint, so that its short frames get through while the game keeps
    // the GPU busy.
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    const bool want_hint = g_settings.present_low_latency_queue;
    bool hinted = false;
    const auto create = [&](D3D12_COMMAND_QUEUE_PRIORITY level) {
        qd.Priority = level;
        hinted = want_hint && low_latency_hint(g_dev.native);
        HRESULT r = g_dev.native->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_pres.queue));
        if (FAILED(r) && hinted) {  // (a driver that cannot make it: a queue without it)
            hinted = false;
            r = g_dev.native->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_pres.queue));
        }
        return r;
    };
    const char* priority = "global realtime";
    hr = enable_priority_privilege() ? create(D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME) : E_ACCESSDENIED;
    if (FAILED(hr)) {
        priority = "high (realtime needs the game run as administrator)";
        hr = create(D3D12_COMMAND_QUEUE_PRIORITY_HIGH);
    }
    if (FAILED(hr)) {
        priority = "normal";
        if (FAILED(hr = create(D3D12_COMMAND_QUEUE_PRIORITY_NORMAL))) return fail("CreateCommandQueue", hr);
    }
    g_pres.low_latency = want_hint;
    g_pres.queue->SetName(L"Reflex2Warp presenter queue");
    {
        const char* oob = g_settings.out_of_band_queue ? notify_out_of_band(g_pres.queue.Get()) : "off";
        char text[256];
        std::snprintf(text, sizeof(text), "GPU priority %s; NVIDIA low-latency queue: %s; NVIDIA out-of-band queue: %s", priority,
                      !want_hint ? "off" : hinted ? "on" : "not available", oob);
        {
            std::lock_guard<std::mutex> lock(g_pres_status_mutex);
            std::snprintf(g_pres_queue, sizeof(g_pres_queue), "%s", text);
        }
        logf(Log::info, "presenter queue: %s", text);
    }
    if (FAILED(hr = g_dev.native->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_pres.fence)))) return fail("CreateFence", hr);
    g_pres.fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    {
        // (Measurements only: without them the presenter works the same.)
        D3D12_QUERY_HEAP_DESC qh{};
        qh.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qh.Count = kPSlots * 2;
        g_pres.ts_freq = 0;
        if (SUCCEEDED(g_dev.dev->CreateQueryHeap(&qh, IID_PPV_ARGS(&g_pres.ts_heap))))
            g_pres.ts_readback = make_buffer(kPSlots * 2 * sizeof(uint64_t), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                             D3D12_RESOURCE_STATE_COPY_DEST, L"Reflex2Warp presenter timestamps");
        if (!g_pres.ts_heap || !g_pres.ts_readback || FAILED(g_pres.queue->GetTimestampFrequency(&g_pres.ts_freq)) || !g_pres.ts_freq ||
            FAILED(g_pres.queue->GetClockCalibration(&g_pres.cal_gpu, &g_pres.cal_cpu))) {
            g_pres.ts_heap.Reset();
            g_pres.ts_readback.Reset();
            g_pres.ts_freq = 0;
        }
    }
    for (PSlot& s : g_pres.slots) {
        if (FAILED(hr = g_dev.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s.allocator))))
            return fail("CreateCommandAllocator", hr);
        if (FAILED(hr = make_list(s.allocator.Get(), s.list, s.exec))) return fail("creating a command list", hr);
        s.exec->SetName(L"Reflex2Warp own presentation");
        s.matrix = make_buffer(256, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ,
                               L"Reflex2Warp presenter matrix buffer");
        if (!s.matrix) return fail("creating a buffer", E_OUTOFMEMORY);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (FAILED(hr = s.matrix->Map(0, &none, &p)) || !p) return fail("mapping the matrix buffer", hr);
        s.matrix_ptr = static_cast<float*>(p);
        write_matrix(s.matrix_ptr, CamParams{}, 0, 0);
        s.fence_value = 0;
    }
    {
        // Values of an earlier presenter's fence mean nothing to this one.
        std::lock_guard<std::mutex> lock(g_sets_mutex);
        for (Set& s : g_frame.sets) s.last_read = 0;
    }
    std::lock_guard<std::mutex> lock(g_pres_latch_mutex);
    g_pres.ready = true;
    return true;
}

// Waits for `handle` (or `ms`) while keeping the thread's window messages moving.
void wait_pumping(Overlay& overlay, HANDLE handle, DWORD ms) {
    const int64_t end = qpc_now() + int64_t(double(ms) * double(qpc_freq()) / 1000.0);
    for (;;) {
        overlay.pump();
        const int64_t now = qpc_now();
        if (now >= end) return;
        const DWORD left = DWORD(qpc_ms(end - now)) + 1;
        const DWORD r = handle ? MsgWaitForMultipleObjectsEx(1, &handle, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE)
                               : MsgWaitForMultipleObjectsEx(0, nullptr, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0 && handle) return;
        if (r == WAIT_TIMEOUT || r == WAIT_FAILED) return;
    }
}

// Pace the start of work, before selecting the camera and picture. Keep a deadline
// across frames so that recording time is not charged on top of the frame period.
struct PresenterPacing {
    int cap = 0;
    int64_t next = 0;
    int64_t interval = 0;

    bool configure(int fps, int64_t display_period) {
        fps = std::max(0, fps);
        const bool changed = cap != fps || (!fps && interval && interval != display_period);
        if (changed) next = 0;
        cap = fps;
        interval = cap ? std::max<int64_t>(1, (qpc_freq() + cap / 2) / cap) : display_period;
        return changed;
    }

    int64_t begin(int64_t now, UINT latency) {
        // A long GPU stall or pause must not produce a burst of catch-up frames.
        if (!next || now - next > interval / 2) next = now;
        next += interval;
        return now + int64_t(latency - 1) * interval;
    }
};

// DLSS Frame Generation can supply several pictures during one game-frame
// interval, so the presenter may need the user-selected queue depth there.
// Without it, target the next available refresh, with no extra queue lead.
UINT presenter_latency(bool grouped, int configured) {
    return grouped ? UINT(std::clamp(configured, 1, 3)) : 1u;
}

void sleep_until(int64_t due, HANDLE timer) {
    for (;;) {
        const int64_t now = qpc_now();
        if (now >= due || g_pres_stop.load()) return;
        const double ms = qpc_ms(due - now);
        if (ms > 0.7 && timer) {
            LARGE_INTEGER d;
            d.QuadPart = -int64_t(std::min(ms - 0.4, 16.0) * 10000.0);
            if (SetWaitableTimer(timer, &d, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer, 22);
                continue;
            }
        }
        if (ms > 2.0) {
            Sleep(1);
        } else {
            YieldProcessor();
        }
    }
}

// What the presenter shows this refresh.
struct Shown {
    ComPtr<ID3D12Resource> color, ui, mask, depth, flow;
    CamParams cam;
    bool hud = false, masked = false;
};

// Measurements over a while, then their quantiles.
template <int N = 512>
struct Samples {
    float v[N];
    int n = 0;
    void add(double x) {
        if (n < N) v[n++] = float(x);
    }
    float at(double q) {  // (0..1)
        if (!n) return 0.0f;
        const int k = std::min(n - 1, int(q * n));
        std::nth_element(v, v + k, v + n);
        return v[k];
    }
};

void presenter_loop(Overlay& overlay, HANDLE timer) {
    uint64_t sequence = 0;
    char why[256] = "";
    char last_error[256] = "";
    int64_t retry_after = 0, fps_start = qpc_now();
    PresenterPacing pacing;
    uint64_t fps_count = 0, new_count = 0;
    DirectTurns turns;
    int64_t last_turn_log = 0;
    HMONITOR monitor = nullptr;
    int64_t period = qpc_freq() / 60, monitor_check = 0;
    Samples<> waits, works;
    int64_t shown_prev = 0;
    uint64_t gaps = 0, late = 0;
    const auto reset_rates = [&] {
        fps_start = qpc_now();
        fps_count = new_count = gaps = late = 0;
        shown_prev = 0;
    };
    int current = -1;
    bool last_grouped = false;
    PictureWarp current_warp;
    int64_t first_shown = 0;
    GroupRefresh group_refresh;
    uint64_t current_gen = ~0ull;
    // Frame generation, for ReShade.log every 10 s: how many refreshes each picture stayed on screen (stays[n], 4: more),
    // the pictures never shown, and the time from a picture's camera to its first refresh.
    uint64_t stays[5] = {}, stay_now = 0, skipped = 0, shown_seq = 0;
    Samples<2560> delays;
    int64_t fg_stats_start = qpc_now();
    const auto hide_presenter = [&](const char* reason) {
        if (overlay.shown()) logf(Log::info, "own presentation hidden: %s", reason);
        overlay.show(false);
        g_pres_shown = false;
        if (current >= 0) {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (current_gen == g_pub.generation) {
                g_pub.discard_through = std::max(g_pub.discard_through, g_frame.sets[current].seq);
                g_pub.reading = -1;
            }
            current = -1;
        }
        first_shown = 0;
        reset_ahead();
        g_cam_delay = g_show_delay = g_steady_delay = 0;
        turns = {};
        reset_rates();
        pacing.next = 0;
        g_lw.routes = {};
        stay_now = shown_seq = 0;
    };
    const auto error = [&](const char* text, double retry_ms) {
        set_pres_status("not shown: %s", text);
        if (std::strcmp(text, last_error) != 0) {
            logf(Log::warning, "own presentation: %s", text);
            std::snprintf(last_error, sizeof(last_error), "%s", text);
        }
        retry_after = qpc_now() + int64_t(retry_ms * double(qpc_freq()) / 1000.0);
        hide_presenter(text);
    };
    while (!g_pres_stop.load()) {
        overlay.pump();
        if (Overlay::rtss_loaded()) {
            hide_presenter("RTSS detected");
            break;
        }
        if (qpc_ms(qpc_now() - fps_start) >= 1000.0) {
            const double ms = qpc_ms(qpc_now() - fps_start);
            if (turns.count) {
                if (ms_since(last_turn_log) >= 3000.0) {
                    if (turns.relative_pictures)
                        logf(Log::info, "DLSS background: %d pictures, %d motion grids, %d consistent estimates",
                             turns.relative_pictures, turns.sampled_pictures, turns.estimated_pictures);
                    if (turns.live_mouse)
                        logf(Log::info, "own presentation: matched mouse input at submission %d/%llu times, source age %.1f ms",
                             turns.live_mouse, (unsigned long long)fps_count, qpc_ms(g_show_delay.load()));
                    logf(Log::info, "own presentation turns: %d of %d extra submissions changed >= 0.25 px, peak %.3f deg (~%.2f px), %d/%d missing views",
                         turns.changed, turns.extra, turns.peak, turns.peak_px, turns.missing, turns.count);
                    if (turns.moved || turns.peak_move > 0.0001f)
                        logf(Log::info, "UE4 travel: %d of %d repeats advanced, peak %.3f%% of orbit radius",
                             turns.moved, turns.extra, 100.0f * turns.peak_move);
                    last_turn_log = qpc_now();
                }
                turns.publish_turns(true);
            }
            // Opening ReShade can hide this window. Keep the last full, active
            // sample readable in Status, excluding time spent in a menu.
            if (overlay.shown()) {
                g_pres_fps = float(double(fps_count) * 1000.0 / ms);
                g_pres_new_fps = float(double(new_count) * 1000.0 / ms);
                g_pres_late = gaps ? float(double(late) / double(gaps)) : 0.0f;
            }
            reset_rates();
            g_pres_gpu_wait = waits.at(0.5);
            g_pres_gpu_wait_hi = waits.at(0.9);
            g_pres_gpu_work = works.at(0.5);
            waits.n = works.n = 0;
            // The GPU's clock against QPC drifts a little: calibrated again every second.
            if (g_pres.ready.load() && g_pres.ts_freq) g_pres.queue->GetClockCalibration(&g_pres.cal_gpu, &g_pres.cal_cpu);
        }
        if (qpc_ms(qpc_now() - fg_stats_start) >= 10000.0) {
            const uint64_t pictures = stays[1] + stays[2] + stays[3] + stays[4];
            if (pictures && delays.n)
                logf(Log::info,
                     "own presentation with frame generation: pictures used for 1/2/3/4+ submissions = %llu/%llu/%llu/%llu, skipped "
                     "%llu; from a picture's camera to its first target %.1f ms (10%%: %.1f, 90%%: %.1f)",
                     (unsigned long long)stays[1], (unsigned long long)stays[2], (unsigned long long)stays[3],
                     (unsigned long long)stays[4], (unsigned long long)skipped, delays.at(0.5), delays.at(0.1), delays.at(0.9));
            std::fill_n(stays, 5, 0ull);
            skipped = 0;
            delays.n = 0;
            fg_stats_start = qpc_now();
        }

        // What the game's present thread published.
        HWND hwnd;
        uint32_t w, h;
        int fps_cap;
        bool in_order;
        UINT latency;
        DXGI_FORMAT format;
        DXGI_COLOR_SPACE_TYPE space;
        bool wanted, have_set;
        char hide[192];
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            hwnd = g_pub.hwnd;
            w = g_pub.w;
            h = g_pub.h;
            fps_cap = g_pub.fps_cap;
            in_order = g_pub.grouped;
            latency = presenter_latency(in_order, g_pub.queued_frames);
            format = g_pub.format;
            space = g_pub.space;
            wanted = g_pub.wanted_until && qpc_now() < g_pub.wanted_until;
            have_set = (g_pub.generation == current_gen && current >= 0) || g_pub.latest >= 0;
            std::memcpy(hide, g_pub.hide_reason, sizeof(hide));
        }
        // Quicker than the game's next frame: menus, other windows.
        const bool testing = g_settings.test_yaw != 0.0f;
        if (wanted && !testing && !is_foreground()) {
            wanted = false;
            std::snprintf(hide, sizeof(hide), "the game is not the foreground window");
        } else if (wanted && !testing && g_settings.skip_when_cursor && cursor_visible()) {
            wanted = false;
            std::snprintf(hide, sizeof(hide), "mouse cursor visible");
        }
        if (g_dev.removed.load()) break;
        if (!wanted || !have_set || !g_dev.ready.load()) {
            const char* reason = !wanted ? (hide[0] ? hide : "no game frames") : "waiting for the first captured frame";
            hide_presenter(reason);
            set_pres_status("hidden: %s", reason);
            wait_pumping(overlay, g_pres_wake, 8);
            continue;
        }
        if (qpc_now() < retry_after) {
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }
        if (g_pres.ready.load() && g_pres.low_latency != g_settings.present_low_latency_queue) {
            hide_presenter("presenter queue changed");
            wait_pres_idle();
            overlay.destroy();  // it holds a non-owning reference to the old queue
            release_presenter();
            continue;
        }
        if (!init_presenter(why, sizeof(why))) {
            error(why, 3000.0);
            continue;
        }
        Overlay::Config cfg;
        cfg.game = hwnd;
        cfg.queue = g_pres.queue.Get();  // (the factory: the system's, see Overlay)
        cfg.width = w;
        cfg.height = h;
        cfg.format = format;
        cfg.color_space = space;
        if (!overlay.matches(cfg) && !wait_pres_idle()) continue;
        if (!overlay.ensure(cfg, why, sizeof(why))) {
            error(why, 3000.0);
            continue;
        }
        g_pres_queued = int(latency);
        last_error[0] = 0;
        if (!overlay.track()) {
            hide_presenter("game window inactive or minimised");
            set_pres_status("hidden: game window inactive or minimised");
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }

        const HMONITOR current_monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (monitor != current_monitor || qpc_now() >= monitor_check) {
            monitor = current_monitor;
            period = refresh_period(monitor);
            monitor_check = qpc_now() + qpc_freq();
            g_refresh_hz = float(qpc_freq()) / float(period);
        }
        if (pacing.configure(fps_cap, period)) {
            turns = {};
            reset_rates();
            logf(Log::info, "own presentation: manual cap %d fps (0 = refresh), display %.2f Hz", pacing.cap, g_refresh_hz.load());
        }
        // Recheck focus and window placement even at a very low manual cap.
        if (pacing.next - qpc_now() > qpc_freq() / 100) {
            wait_pumping(overlay, nullptr, 5);
            continue;
        }
        if (pacing.next) sleep_until(pacing.next, timer);
        if (g_pres_stop.load()) break;
        if (!overlay.track()) {
            hide_presenter("game window inactive or minimised");
            continue;
        }
        ++sequence;
        const int64_t due = pacing.begin(qpc_now(), latency);

        // The newest captured frame the GPU has finished. (Without a frame cap the game runs ahead of the GPU: the
        // set it published last is usually still being rendered, the ones before it finish first.) With frame
        // generation, every picture in turn instead, at most one refresh behind (fg::next_picture): DLSS paces its
        // pictures, and the newest alone would leave one out whenever two finish within one refresh.
        Shown shown;
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (g_pub.generation != current_gen) {
                g_lw.routes = {};
                current = -1;
                current_gen = g_pub.generation;
                stay_now = shown_seq = 0;
            }
            const uint64_t done = g_dev.fence->GetCompletedValue();
            if (done == UINT64_MAX) break;
            uint64_t seqs[kSets];
            bool finished[kSets];
            for (int i = 0; i < kSets; ++i) {
                seqs[i] = g_frame.sets[i].seq;
                finished[i] = done >= g_frame.sets[i].ready;
            }
            if (current >= 0 && seqs[current] <= g_pub.discard_through) current = -1;
            const int pick = fg::next_picture(seqs, finished, kSets, current >= 0 ? seqs[current] : g_pub.discard_through, in_order);
            if (pick >= 0) {
                const Set& s = g_frame.sets[pick];
                if (stay_now) {
                    ++stays[std::min<uint64_t>(stay_now, 4)];
                    if (shown_seq && s.seq > shown_seq + 1) skipped += s.seq - shown_seq - 1;
                }
                stay_now = 0;
                shown_seq = s.seq;
                current = pick;
                current_warp = {};
                first_shown = due;
                group_refresh = {};
                if (s.has_flow) shown.flow = s.flow_readback;
                note_shown(s.cam, due, last_grouped != s.cam.grouped);
                last_grouped = s.cam.grouped;
                if (s.cam.grouped && s.cam.base.ok) delays.add(qpc_ms(due - s.cam.base.t));
            }
            g_pub.reading = current;  // the capture side leaves it alone
            if (current >= 0 && g_frame.sets[current].color && g_frame.w == w && g_frame.h == h) {
                const Set& s = g_frame.sets[current];
                shown.color = s.color;
                shown.ui = s.ui;
                shown.mask = s.mask;
                shown.depth = s.depth;
                shown.cam = s.cam;
                shown.cam.first_shown = first_shown;
                shown.hud = s.hud;
                shown.masked = s.masked;
            }
        }
        if (!shown.color || !shown.depth) continue;
        if (shown.flow) {
            group_refresh.end = read_background(shown.flow.Get(), shown.cam);
            group_refresh.sampled = true;
        }

        // A presenter slot the GPU has finished with.
        const int pi = g_pres.next;
        PSlot& ps = g_pres.slots[pi];
        if (!wait_fence(g_pres.fence.Get(), g_pres.fence_event, ps.fence_value, 100)) {
            if (g_pres.fence->GetCompletedValue() == UINT64_MAX) break;
            set_pres_status("waiting for the GPU");
            continue;
        }
        g_pres.next = (pi + 1) % kPSlots;
        {
            std::lock_guard<std::mutex> lock(ps.cam_mutex);
            ps.active = false;
        }
        // The slot's last frame: when the GPU started its work, and for how long it ran.
        if (ps.timed && g_pres.ts_readback && g_pres.ts_freq) {
            void* data = nullptr;
            const D3D12_RANGE range{SIZE_T(pi) * 16, SIZE_T(pi) * 16 + 16};
            if (SUCCEEDED(g_pres.ts_readback->Map(0, &range, &data)) && data) {
                uint64_t t[2];
                std::memcpy(t, static_cast<const uint8_t*>(data) + SIZE_T(pi) * 16, sizeof(t));
                const D3D12_RANGE none{0, 0};
                g_pres.ts_readback->Unmap(0, &none);
                if (t[0] && t[1] >= t[0]) {
                    const double to_qpc = double(qpc_freq()) / double(g_pres.ts_freq);
                    const double start = double(g_pres.cal_cpu) + (double(t[0]) - double(g_pres.cal_gpu)) * to_qpc;
                    waits.add(std::max(0.0, qpc_ms(int64_t(start) - ps.submitted)));
                    works.add(double(t[1] - t[0]) * 1000.0 / double(g_pres.ts_freq));
                }
            }
        }
        ps.timed = false;
        for (auto& r : ps.held) r.Reset();
        if (FAILED(ps.allocator->Reset()) || FAILED(ps.list->Reset(ps.allocator.Get(), nullptr))) {
            error("could not reset the command list", 1000.0);
            continue;
        }
        ID3D12GraphicsCommandList* L = ps.list.Get();
        if (g_pres.ts_heap) L->EndQuery(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2));
        if (!ensure_latewarp(L, w, h, &wait_pres_idle)) {
            L->Close();
            char text[300];
            std::snprintf(text, sizeof(text), "Frame Warp is not available: %s", g_lw.status);
            error(text, 1000.0);
            continue;
        }
        if (!g_pres.out || g_pres.out_w != w || g_pres.out_h != h) {
            if (!wait_pres_idle()) {
                L->Close();
                continue;
            }
            g_pres.out = make_texture(w, h, kWarpFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                      L"Reflex2Warp presenter output");
            g_pres.out_w = g_pres.out ? w : 0;
            g_pres.out_h = g_pres.out ? h : 0;
        }
        if (g_pres.pso_format != overlay.format() || !g_pres.pso) {
            g_pres.pso = make_blit_pso(overlay.format());
            g_pres.pso_format = g_pres.pso ? overlay.format() : DXGI_FORMAT_UNKNOWN;
        }
        ID3D12Resource* back = overlay.current_back_buffer();
        if (!g_pres.out || !g_pres.pso || !back) {
            L->Close();
            error("could not create the presenter's textures", 3000.0);
            continue;
        }

        const UINT base = kPresBase + UINT(pi) * kPSlotDescriptors;
        write_srv(base + 0, g_pres.out.Get(), kWarpFormat);
        write_srv(base + 1, shown.hud ? shown.ui.Get() : nullptr, shown.hud ? kWarpFormat : DXGI_FORMAT_R8G8B8A8_UNORM);
        write_srv(base + 2, shown.masked ? shown.mask.Get() : nullptr, shown.masked ? kMaskFormat : DXGI_FORMAT_R8G8B8A8_UNORM);

        WarpInputs in;
        in.out = g_pres.out.Get();
        in.hudless = shown.color.Get();
        in.ui = shown.hud && !shown.cam.blend_ui ? shown.ui.Get() : nullptr;
        in.depth = shown.depth.Get();
        in.mask = shown.masked ? shown.mask.Get() : nullptr;
        in.matrix = ps.matrix.Get();
        in.w = w;
        in.h = h;
        const int64_t aim_now = qpc_now();
        // Below 100% a picture without camera matrices, and a direct DLSS camera at 0%, are tied to the picture even
        // when the GPU runs late. With FG the last mouse sample is taken just before submission.
        const bool fixed_refresh = !shown.cam.grouped &&
            ((shown.cam.relative_depth && g_settings.latency_reduction < 1.0f) ||
             (shown.cam.direct && g_settings.follow_game_camera && g_settings.latency_reduction == 0.0f));
        View fixed_view, clean_view;
        if (fixed_refresh) fixed_view = presenter_view(due, shown.cam, &group_refresh);
        in.route = select_route(shown.cam, h, sequence, aim_now, fixed_refresh || (!shown.cam.grouped && presenter_aim_stable(due, aim_now)),
                                [&] {
                                    clean_view = fixed_refresh ? fixed_view : presenter_view(std::max(aim_now, due), shown.cam);
                                    return clean_view;
                                });
        if (!evaluate_latewarp(L, in)) {
            L->Close();
            if (in.route == WarpRoute::clean && g_lw.fixed_failed) continue;
            char text[300];
            std::snprintf(text, sizeof(text), "Frame Warp failed: %s", g_lw.status);
            error(text, 1000.0);
            continue;
        }

        // The warped picture into the overlay's back buffer.
        ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
        L->SetDescriptorHeaps(1, heaps);  // NGX replaced them
        L->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
        L->SetPipelineState(g_pres.pso.Get());
        {
            D3D12_RESOURCE_BARRIER b[2] = {
                transition(g_pres.out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                transition(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET)};
            L->ResourceBarrier(2, b);
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtv_at(UINT(kSlots + pi));
        D3D12_RENDER_TARGET_VIEW_DESC rd{};
        rd.Format = overlay.format();
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_dev.dev->CreateRenderTargetView(back, &rd, rtv);
        L->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
        const D3D12_RESOURCE_DESC td = back->GetDesc();
        const D3D12_VIEWPORT vp{0.0f, 0.0f, float(td.Width), float(td.Height), 0.0f, 1.0f};
        const D3D12_RECT sc{0, 0, LONG(td.Width), LONG(td.Height)};
        L->RSSetViewports(1, &vp);
        L->RSSetScissorRects(1, &sc);
        L->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        uint32_t view = uint32_t(g_settings.debug_view);
        if ((view == 1 && !shown.hud) || (view == 2 && !shown.masked)) view = 0;
        set_blit_params(L, view, uint32_t(overlay.conversion()), w, h, ps.matrix.Get(), gpu_at(base),
                        true, 0, false, false, shown.cam.blend_ui);
        L->DrawInstanced(3, 1, 0, 0);
        {
            D3D12_RESOURCE_BARRIER a[2] = {
                transition(g_pres.out.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
                transition(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT)};
            L->ResourceBarrier(2, a);
        }
        if (g_pres.ts_heap) {
            L->EndQuery(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2 + 1));
            L->ResolveQueryData(g_pres.ts_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, UINT(pi * 2), 2, g_pres.ts_readback.Get(), UINT64(pi) * 16);
        }
        if (FAILED(L->Close())) {
            error("could not close the command list", 1000.0);
            continue;
        }

        // (The blit's edge smear reads the slot's matrix buffer: after a clean pass it holds that pass's view.)
        bool view_ok = true;
        View submitted_view;
        if (in.route == WarpRoute::clean) {
            store_matrix(ps.matrix_ptr, g_lw.fixed.matrix);
            if (g_ahead.follows && !shown.cam.hold_picture) g_ahead.able = qpc_now();
        } else if (fixed_refresh) {
            view_ok = write_matrix_view(ps.matrix_ptr, shown.cam, fixed_view);
        } else {
            // Sample once per refresh before Execute. Present can block until
            // after both the warp and its edge fill have read this buffer.
            submitted_view = presenter_view(std::max(qpc_now(), due), shown.cam);
            view_ok = write_matrix_view(ps.matrix_ptr, shown.cam, submitted_view);
            if (view_ok && submitted_view.fg_mouse) ++g_fg_mouse_own;
        }
        if (!stay_now)
            ahead_frame(shown.cam, in.route == WarpRoute::clean ? clean_view : fixed_refresh ? fixed_view : submitted_view, due,
                        shown.cam.grouped || g_settings.latency_reduction >= 0.99f ? 0 : aim_delay());
        ID3D12CommandList* lists[] = {ps.exec};
        ps.submitted = qpc_now();
        g_pres.queue->ExecuteCommandLists(1, lists);
        g_lw.routes.submitted(in.route, sequence, ps.submitted);
        ps.timed = g_pres.ts_heap != nullptr;
        const HRESULT hr = overlay.present();
        const uint64_t value = ++g_pres.fence_next;
        if (FAILED(g_pres.queue->Signal(g_pres.fence.Get(), value))) {
            error("presenter fence signal failed", 0.0);
            break;
        }
        {
            std::lock_guard<std::mutex> lock(ps.cam_mutex);
            ps.cam = shown.cam;
            ps.target = due;
            ps.fence_value = value;
            // Keep the sampled turn identical for Latewarp and the edge pass.
            ps.active = !shown.cam.grouped && !paired_mouse(shown.cam) && !fixed_refresh && in.route != WarpRoute::clean;
        }
        ps.held[0] = shown.color;
        ps.held[1] = shown.ui;
        ps.held[2] = shown.mask;
        ps.held[3] = shown.depth;
        {
            std::lock_guard<std::mutex> lock(g_sets_mutex);
            if (current >= 0 && g_pub.generation == current_gen) g_frame.sets[current].last_read = value;
        }
        if (hr == S_FALSE) break;  // RTSS started while this frame was being recorded
        if (hr == DXGI_STATUS_OCCLUDED) {
            hide_presenter("the display is not available");
            wait_pumping(overlay, g_pres_wake, 50);
            continue;
        }
        if (FAILED(hr)) {
            char text[128];
            const HRESULT reason = g_dev.native->GetDeviceRemovedReason();
            if (FAILED(reason)) {
                std::snprintf(text, sizeof(text), "Present failed (0x%08X), device removed (0x%08X)", unsigned(hr), unsigned(reason));
                error(text, 0.0);
                break;
            }
            std::snprintf(text, sizeof(text), "Present failed (0x%08X)", unsigned(hr));
            error(text, 3000.0);
            continue;
        }
        const int64_t last_present = qpc_now();
        if (!overlay.shown()) reset_rates();
        if (shown_prev) {
            const int64_t gap = last_present - shown_prev;
            ++gaps;
            if (gap * 2 > pacing.interval * 3) ++late;
        }
        shown_prev = last_present;
        if (fixed_refresh) {
            if (!stay_now && shown.cam.relative_depth && g_settings.follow_game_camera) {
                ++turns.relative_pictures;
                turns.sampled_pictures += group_refresh.sampled;
                turns.estimated_pictures += group_refresh.end.valid;
            }
            turns.record(fixed_view, !stay_now, focal_pixels(shown.cam, h), &shown.cam);
        } else if (submitted_view.live_mouse && view_ok) {
            turns.record(submitted_view, !stay_now, focal_pixels(shown.cam, h));
        } else turns.last = {};
        ++fps_count;
        if (!stay_now) ++new_count;
        ++stay_now;
        ++g_pres_presented;
        current_warp.submitted(shown.cam, view_ok);
        if (!overlay.track()) {
            hide_presenter("game window inactive or minimised");
            continue;
        }
        if (!overlay.shown()) {
            overlay.show(true);
            logf(Log::info, "own presentation shown: %s", overlay.description());
        }
        g_pres_shown = true;
        set_pres_status("%.0f submissions/s, %s", g_pres_fps.load(), overlay.description());
    }
}

DWORD WINAPI presenter_main(void* module) {
    t_own_commands = true;
    // Reflex markers sent for the overlay's presents (a component hooking every swap chain's Present) are not the
    // game's: they would hide which game frame is on screen.
    hooks::ignore_markers_on_this_thread();
    // The game's threads keep the CPU busy when it runs without a frame cap: the presenter has to get its turn
    // right after every display refresh. Multimedia class "Games" (MMCSS), else time-critical priority.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    HMODULE avrt = LoadLibraryW(L"avrt.dll");
    HANDLE mmcss = nullptr;
    if (avrt) {
        using SetFn = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        DWORD task = 0;
        if (const auto set = reinterpret_cast<SetFn>(GetProcAddress(avrt, "AvSetMmThreadCharacteristicsW"))) mmcss = set(L"Games", &task);
    }
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    {
        Overlay overlay;
        presenter_loop(overlay, timer);
        wait_pres_idle();
        overlay.destroy();
    }
    if (mmcss) {
        using RevertFn = BOOL(WINAPI*)(HANDLE);
        if (const auto revert = reinterpret_cast<RevertFn>(GetProcAddress(avrt, "AvRevertMmThreadCharacteristics"))) revert(mmcss);
    }
    if (avrt) FreeLibrary(avrt);
    release_presenter();
    g_pres_shown = false;
    g_pres_fps = 0.0f;
    g_refresh_hz = 0.0f;
    set_pres_status("stopped");
    if (timer) CloseHandle(timer);
    if (module) FreeLibraryAndExitThread(static_cast<HMODULE>(module), 0);
    return 0;
}

void start_presenter() {
    if (g_pres_thread || Overlay::rtss_loaded()) return;
    if (!g_pres_wake) g_pres_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_pres_stop = false;
    g_pres_thread = start_thread(presenter_main);
    if (g_pres_thread) logf(Log::info, "presenter thread started");
}

void stop_presenter() {
    if (!g_pres_thread) return;
    g_pres_stop = true;
    if (g_pres_wake) SetEvent(g_pres_wake);
    if (WaitForSingleObject(g_pres_thread, 5000) != WAIT_OBJECT_0) logf(Log::error, "the presenter thread did not stop in time");
    CloseHandle(g_pres_thread);
    g_pres_thread = nullptr;
}

// Only the game thread hands the Latewarp feature between the two presenters.
// Retain the saved choice while RTSS is loaded. Check before starting the presenter.
bool update_presentation_mode(bool want_own, bool rtss = Overlay::rtss_loaded()) {
    const bool blocked = want_own && rtss;
    if (!g_rtss_fallback.exchange(blocked) && blocked)
        logf(Log::warning, "%s", kRtssWarning);
    const bool own = want_own && !blocked;
    if (own != g_overlay_mode) {
        if (own) {
            if (!wait_idle()) return false;
        } else {
            stop_presenter();
            hide_overlay("own presentation is off");
        }
        g_turn_source = 0;
        g_fg.window = {};
        reset_routes();
        g_overlay_mode = own;
    }
    return own;
}

// The game's window, back buffer and colour space for the overlay.
void publish_target(reshade::api::swapchain* swapchain, const D3D12_RESOURCE_DESC& bbd) {
    const HWND hwnd = static_cast<HWND>(swapchain->get_hwnd());
    const DXGI_COLOR_SPACE_TYPE space = dxgi_space(swapchain->get_color_space(), bbd.Format);
    std::lock_guard<std::mutex> lock(g_sets_mutex);
    g_pub.hwnd = hwnd;
    g_pub.fps_cap = g_settings.present_fps_cap;
    g_pub.w = uint32_t(bbd.Width);
    g_pub.h = bbd.Height;
    g_pub.format = typed_format(bbd.Format);
    g_pub.space = space;
}

// ReShade.log notes when the game's camera stops or starts turning with the mouse, and the pivot estimate.
void log_camera_changes() {
    static int last_follow = -2;
    static int64_t last_follow_log = 0;
    const int follow = camera::follows_mouse();
    if (follow != last_follow) {
        if (last_follow != -2 && ms_since(last_follow_log) > 2000.0) {
            logf(Log::info, "game camera: %s", follow < 0 ? "waiting for camera data or input" : camera::follow_reason());
            last_follow_log = qpc_now();
        }
        last_follow = follow;
    }
    static float last_pivot = -1.0f;
    static int64_t last_pivot_log = 0;
    int samples = 0;
    const float pivot = camera::pivot_estimate(&samples);
    if (samples >= 5 && ms_since(last_pivot_log) > 10000.0 && std::fabs(pivot - last_pivot) > 0.15f * std::max(0.05f, last_pivot)) {
        logf(Log::info, "camera pivot estimate: %.3f units in front of the camera (%d turns measured)", pivot, samples);
        last_pivot = pivot;
        last_pivot_log = qpc_now();
    }
}

}  // namespace

// ----------------------------------------------------------------------------------------------------
// Warp
// ----------------------------------------------------------------------------------------------------

uint64_t Warp::present_count() const { return g_presents.load(std::memory_order_relaxed); }

bool Warp::fg_in_game_frames() const {
    const int64_t at = g_fg_in_game.load(std::memory_order_acquire);
    return at && qpc_now() - at < qpc_freq();
}

WarpStatus Warp::status() const {
    std::lock_guard<std::mutex> lock(g_status_mutex);
    WarpStatus st = g_status;
    // The presenter's own lines change between game frames.
    st.frames_warped = g_frames_warped.load();
    st.overlay_shown = g_pres_shown.load();
    st.presented_fps = g_pres_fps.load();
    st.refresh_hz = g_refresh_hz.load();
    st.late_share = g_pres_late.load();
    st.shown_fps = g_pres_new_fps.load();
    st.gpu_wait_ms = g_pres_gpu_wait.load();
    st.gpu_wait_hi_ms = g_pres_gpu_wait_hi.load();
    st.gpu_work_ms = g_pres_gpu_work.load();
    st.queued_frames = g_pres_queued.load();
    st.turn_source = g_turn_source.load();
    for (int i = 0; i < kRoutes; ++i) st.route_share[i] = g_route_share[i].load();
    st.presented = g_pres_presented.load();
    std::lock_guard<std::mutex> pres_lock(g_pres_status_mutex);
    st.turns = st.overlay_mode ? g_own_turns : g_game_turns;
    std::memcpy(st.overlay, g_pres_status, sizeof(st.overlay));
    return st;
}

void Warp::toggle_calibration() {
    int64_t x, y;
    g_input.read(x, y);
    if (!g_calibrating) {
        g_ahead.calibrating = g_calibrating = true;
        g_calib_x0 = x;
        std::snprintf(g_calib_result, sizeof(g_calib_result), "turn exactly 360 degrees in the game, then press the key again");
        return;
    }
    g_ahead.calibrating = g_calibrating = false;
    const long long counts = std::llabs(x - g_calib_x0);
    if (counts < 200) {
        std::snprintf(g_calib_result, sizeof(g_calib_result), "too little mouse movement (%lld counts), try again", counts);
        return;
    }
    const float s = 360.0f / float(counts);
    g_settings.sens_yaw = s;
    g_settings.sens_pitch = s;
    g_settings.sens_auto = false;  // the turn by hand replaces the measurement
    save_settings();
    std::snprintf(g_calib_result, sizeof(g_calib_result), "%lld counts per turn = %.5f degrees per count (saved, set by hand)", counts, s);
    logf(Log::info, "calibration: %s", g_calib_result);
}

void Warp::on_init_swapchain(reshade::api::swapchain*) {
    // The frame textures follow the new back buffers at the next present (ensure_frame).
}

void Warp::on_destroy_swapchain(reshade::api::swapchain*) {
    hide_overlay("the game recreates its swap chain");
    camera::clear_batches();
    // Our lists that use the back buffers must finish before the game resizes or releases them.
    if (g_dev.ready.load()) wait_idle();
}

void Warp::on_destroy_device(reshade::api::device* device) {
    if (g_dev.ready.load() && device && reinterpret_cast<ID3D12Device*>(device->get_native()) == g_dev.native) teardown();
    std::lock_guard<std::mutex> lock(g_ngx_dev_mutex);
    g_ngx_device.Reset();
}

void Warp::on_init_command_list(reshade::api::command_list* cmd_list) {
    if (t_want_native_list && cmd_list) t_native_list = reinterpret_cast<ID3D12GraphicsCommandList*>(cmd_list->get_native());
}

bool Warp::wants_capture(HudSource source) const {
    if (!g_settings.enabled || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_relaxed) || g_dev.removed.load()) return false;
    const int cur = g_hud_latest.load();
    return !(cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() > int(source));
}

bool Warp::capture_hudless(ID3D12GraphicsCommandList* list, ID3D12Resource* src, uint32_t state, HudSource source, const uint32_t* extent) {
    if (!list || !src || !g_settings.hud_enable || !g_dev.ready.load(std::memory_order_acquire) || g_dev.removed.load()) return false;
    if (list->GetType() != D3D12_COMMAND_LIST_TYPE_DIRECT) return false;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    Frame& f = g_frame;
    if (!f.hud[0] || !f.hud[1]) return false;
    const uint64_t frame = g_presents.load();
    const int cur = g_hud_latest.load();
    const bool cur_this_frame = cur >= 0 && g_hud_frame[cur].load() == frame;
    if (cur_this_frame && g_hud_source[cur].load() > int(source)) return false;
    const HudCopy copy = hud_copy(src, extent);
    if (!copy.ok) return false;
    const int k = cur_this_frame ? cur : ((cur + 1) & 1);
    record_copy(list, src, D3D12_RESOURCE_STATES(state), f.hud[k].Get(), copy.use_box ? &copy.box : nullptr);
    g_hud_frame[k] = frame;
    g_hud_source[k] = int(source);
    g_hud_latest = k;
    ++g_captures[int(source)];
    return true;
}

void Warp::invalidate_capture(HudSource source) {
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    const int cur = g_hud_latest.load();
    if (cur >= 0 && g_hud_frame[cur].load() == g_presents.load() && g_hud_source[cur].load() == int(source)) g_hud_frame[cur] = ~0ull;
}

bool Warp::capture_hud_draw(ID3D12GraphicsCommandList* list, ID3D12Resource* texture, uint32_t state) {
    // The tracking record is thread-local. Never guess a token from another
    // thread's most recent Present, and never retain the game's resource.
    const HudDraw draw = t_hud_draw;
    t_hud_draw = {};
    if (!texture || !draw.blended || draw.target != reinterpret_cast<uint64_t>(texture) || ms_since(draw.tagged) > 100.0 ||
        !g_settings.enabled || !g_settings.hud_enable || !g_settings.hud_streamline || !g_settings.hud_patterns)
        return false;
    SlTag t;
    t.type = 2;
    t.list = list;
    t.resource = texture;
    t.state = state;
    t.has_index = true;
    t.index = draw.index;
    return snapshot_fg_tag(g_tags_draw, t, draw.tagged);
}

void Warp::on_sl_tag(const SlTag& t) {
    if (!t.resource || !g_settings.enabled) return;
    if (t.type == 2) {  // HUD-less colour
        t_hud_draw = {};
        if (!g_settings.hud_enable || !g_settings.hud_streamline) return;
        if (t.until_present) {
            // Still valid at present, maybe not yet drawn now: copied when the frame is captured.
            store_tag(g_tags_hudless, t);
        } else if (t.has_index && saving_fg_tags()) {
            // FG matches the game frame. Never substitute an unindexed copy if the ring is busy.
            snapshot_fg_tag(g_tags_hudless, t);
        } else if (t.state != ~0u) {
            // Ordinary capture only needs the picture for this Present.
            capture_hudless(t.list, t.resource, t.state, HudSource::streamline, t.extent);
        }
    } else if (t.type == 23 || t.type == 69) {
        if (t.until_present && (t.has_index || t.tag_batch) && g_settings.hud_enable && g_settings.hud_streamline)
            store_tag(t.type == 69 ? g_tags_alpha : g_tags_ui, t);
    } else if (t.type == 1) {  // motion vectors, only read together with this frame's depth
        if (!(t.has_index || (t.until_present && t.tag_batch)) || !character_protection(g_settings)) return;
        if (t.until_present) store_tag(g_tags_motion, t);
        else snapshot_fg_tag(g_tags_motion, t);
    } else if (t.type == 0) {
        if (!g_settings.use_depth) return;
        if (t.until_present) {
            store_tag(g_tags_depth, t);
            g_sl_depth_qpc = qpc_now();
        } else if (snapshot_fg_tag(g_tags_depth, t)) {
            g_snapshot_depth_qpc = qpc_now();
        }
    }
}

Warp::FgHud Warp::record_fg_hud(ID3D12GraphicsCommandList* list, ID3D12Resource* scene, ID3D12Resource* ui, bool alpha_only,
                                ID3D12Resource* finished, const FgTurn& camera) {
    FgHud out;
    if (!list || !scene || !ui || scene == ui || !g_settings.enabled || !g_settings.fg_support ||
        !g_settings.hud_enable || !g_settings.hud_streamline || t_own_commands) return out;
    std::shared_lock<std::shared_mutex> device(g_dev_lock, std::try_to_lock);
    if (!device.owns_lock() || !g_dev.ready.load() || g_dev.removed.load()) return out;
    ComPtr<ID3D12Device> dev;
    ComPtr<ID3D12GraphicsCommandList2> marker;
    const auto type = list->GetType();
    if (!g_dev.pso_fg_hud || (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) ||
        !(g_dev.depth_marker_support & (1u << unsigned(type))) ||
        FAILED(list->GetDevice(IID_PPV_ARGS(&dev))) || (dev.Get() != g_dev.dev.Get() && dev.Get() != g_dev.native) ||
        FAILED(list->QueryInterface(IID_PPV_ARGS(&marker)))) {
        ++g_fg_hud_rejected;
        return out;
    }
    const auto sd = scene->GetDesc(), ud = ui->GetDesc();
    const auto ui_fmt = ui_view(ud.Format, alpha_only);
    std::unique_lock<std::mutex> lock(g_hud_mutex, std::try_to_lock);
    if (!lock.owns_lock()) {
        ++g_fg_hud_busy;
        return out;
    }
    const auto fmt = typed_format(g_frame.format);
    const auto w = g_frame.w, h = g_frame.h;
    const auto valid = [w, h](const D3D12_RESOURCE_DESC& d) {
        return d.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.Width == w && d.Height == h &&
               d.DepthOrArraySize == 1 && d.SampleDesc.Count == 1 && !(d.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    };
    if (!valid(sd) || !valid(ud) || ui_fmt == DXGI_FORMAT_UNKNOWN || typed_format(sd.Format) != fmt ||
        sd.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        (fmt != DXGI_FORMAT_R10G10B10A2_UNORM && fmt != DXGI_FORMAT_R8G8B8A8_UNORM && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT)) {
        ++g_fg_hud_rejected;
        return out;
    }
    const uint64_t done = g_dev.fence->GetCompletedValue();
    if (done == UINT64_MAX) return out;
    int k = -1;
    for (int i = 0; i < kFgHudSlots; ++i) {
        const auto& e = g_fg_hud[i];
        if (i == kFgHudRing && k >= 0) break;
        if (e.read_until > done || (e.ticket && !copy_written(kDepthEntries + i, e.ticket))) continue;
        if (k < 0 || e.time < g_fg_hud[k].time) k = i;
    }
    if (k < 0) {
        ++g_fg_hud_busy;
        return out;
    }
    auto& e = g_fg_hud[k];
    if (!e.scene || !e.layer || e.scene->GetDesc().Format != fmt || !valid(e.scene->GetDesc())) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT caps{fmt};
        if (FAILED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &caps, sizeof(caps))) ||
            !(caps.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)) {
            ++g_fg_hud_rejected;
            return out;
        }
        e = {};
        e.scene = make_texture(w, h, fmt, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp FG input scene");
        e.layer = make_texture(w, h, kFgLayerFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp FG input UI");
        if (!e.scene || !e.layer) {
            ++g_fg_hud_rejected;
            return out;
        }
    }
    // The colour reference is optional. Keep only inputs in the same
    // encoding and at the same extent as this evaluation's HUD-less scene.
    bool paired = false;
    if (finished && finished != scene && finished != ui && fmt != DXGI_FORMAT_R16G16B16A16_FLOAT) {
        const auto fd = finished->GetDesc();
        paired = valid(fd) && typed_format(fd.Format) == fmt && fd.Format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    }
    // The opacity that the tag leaves out is recovered in SDR only. The warp in HDR holds all of its UI as solid.
    const bool sdr = g_capture.sdr;
    // The tag's own format, except for one that has only two bits of alpha itself.
    const auto better = ui_fmt == DXGI_FORMAT_R10G10B10A2_UNORM ? DXGI_FORMAT_R8G8B8A8_UNORM : ui_fmt;
    if (paired && sdr && (!e.repaired || e.repaired->GetDesc().Format != better)) {
        D3D12_FEATURE_DATA_FORMAT_SUPPORT caps{better};
        e.repaired = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &caps, sizeof(caps))) &&
                     (caps.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE)
            ? make_texture(w, h, better, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr, L"Reflex2Warp repaired FG UI") : nullptr;
    }
    auto& fix = g_fg_repair;
    const UINT step_bytes = (w + 31) / 32 * ((h + 31) / 32) * 32 + 16;  // (then the count of untagged UI)
    if (paired && (!fix.steps || fix.steps->GetDesc().Width != step_bytes)) {
        bury(std::move(fix.steps));
        bury(std::move(fix.zero));
        fix.steps = make_buffer(step_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp HUD outline steps");
        fix.zero = make_buffer(step_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON,
                               L"Reflex2Warp zeroed steps");  // (a new committed resource is zeroed)
    }
    const bool measure = paired && fix.steps && fix.zero;
    const bool recover = measure && sdr;  // (the count is in `steps`)
    bool track = camera.to_prior != nullptr;
    const UINT small_w = (w + 15) / 16 * 4, small_h = (h + 15) / 16 * 4;
    const UINT thing_bytes = 28 * (small_w / 2) * (small_h / 2);
    if (track && (!fix.evidence || fix.hud[0]->GetDesc().Width != small_w || fix.hud[0]->GetDesc().Height != small_h)) {
        const auto own = [&](ComPtr<ID3D12Resource>& r, UINT width, UINT height, DXGI_FORMAT format, const wchar_t* name) {
            bury(std::move(r));  // (a new committed resource is zeroed)
            r = make_texture(width, height, format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, name);
            track = track && r;
        };
        for (auto& r : fix.hud) own(r, small_w, small_h, DXGI_FORMAT_R32_UINT, L"Reflex2Warp small HUD");
        for (auto& r : fix.world) own(r, small_w / 2, small_h / 2, DXGI_FORMAT_R32_FLOAT, L"Reflex2Warp signs in the world");
        own(fix.evidence, small_w / 2, small_h / 2, DXGI_FORMAT_R32_UINT, L"Reflex2Warp HUD evidence");
        bury(std::move(fix.things));
        fix.things = make_buffer(thing_bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                 D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp things in the HUD");
        track = track && fix.things;
        if (!track) fix.evidence.Reset();
        fix.tracked = 0;
    }
    const bool known = track && !camera.reset && fix.tracked && ms_since(fix.tracked) < 250.0;
    auto* repaired = recover ? e.repaired.Get() : nullptr;
    // NGX inputs are shader-readable here. Only bind them on this list, before
    // an evaluation: the caller restores its descriptor heaps after one anyway.
    OwnCommands own;
    const UINT set = kFgHudBase + k * kFgSetSize;
    write_srv(set, scene, fmt);
    write_srv(set + 1, ui, ui_fmt);
    write_srv(set + 2, paired ? finished : nullptr, fmt);
    write_uav(set + 4, e.scene.Get(), fmt);
    write_uav(set + 5, e.layer.Get(), kFgLayerFormat);
    write_uav(set + 6, repaired, repaired ? better : kFgLayerFormat);  // (an sRGB tag gets no UAV)
    write_uav_raw(set + 7, measure ? fix.steps.Get() : nullptr, step_bytes);
    if (track) fix.newest ^= 1;
    for (int i = 0; i < 2; ++i) {
        write_uav(set + 8 + i, track ? fix.hud[fix.newest ^ i].Get() : nullptr, DXGI_FORMAT_R32_UINT);
        write_uav(set + 10 + i, track ? fix.world[i].Get() : nullptr, DXGI_FORMAT_R32_FLOAT);
    }
    write_uav(set + 12, track ? fix.evidence.Get() : nullptr, DXGI_FORMAT_R32_UINT);
    write_uav_raw(set + 13, track ? fix.things.Get() : nullptr, thing_bytes);
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.fg_rs.Get());
    list->SetPipelineState(g_dev.pso_fg_hud.Get());
    struct {
        UINT w, h, alpha_only, paired, track, known;
        float distant;
        UINT turn;
        float to_prior[16];
        UINT recover;
    } constants{w, h, UINT(alpha_only), UINT(paired), UINT(track), UINT(known), camera.inverted ? 0.0f : 1.0f, 0, {}, UINT(recover)};
    if (track) std::memcpy(constants.to_prior, camera.to_prior, sizeof(constants.to_prior));
    list->SetComputeRoot32BitConstants(0, sizeof(constants) / 4, &constants, 0);
    list->SetComputeRootDescriptorTable(1, gpu_at(set));
    list->SetComputeRootDescriptorTable(2, gpu_at(set + 4));
    constexpr auto ua = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    if (measure) {  // (a buffer starts every submission in the common state and takes its first use's)
        list->CopyResource(fix.steps.Get(), fix.zero.Get());
        barrier(list, fix.steps.Get(), D3D12_RESOURCE_STATE_COPY_DEST, ua);
    }
    D3D12_RESOURCE_BARRIER b[3] = {transition(e.scene.Get(), kNpsr, ua), transition(e.layer.Get(), kNpsr, ua)};
    const UINT barriers = repaired ? 3 : 2;
    if (repaired) b[2] = transition(repaired, kNpsr, ua);
    list->ResourceBarrier(barriers, b);
    D3D12_RESOURCE_BARRIER order{};
    order.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // each pass reads what the one before wrote
    if (track) list->ResourceBarrier(1, &order);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    if (track) {
        const UINT gx = (small_w / 2 + 7) / 8, gy = (small_h / 2 + 7) / 8;
        list->ResourceBarrier(1, &order);
        list->SetPipelineState(g_dev.pso_fg_field.Get());
        list->Dispatch(gx, gy, 1);
        for (UINT i = 0; i < 6; ++i) {  // three rounds of both
            list->ResourceBarrier(1, &order);
            list->SetPipelineState(i % 2 ? g_dev.pso_fg_settle.Get() : g_dev.pso_fg_gather.Get());
            list->SetComputeRoot32BitConstant(0, i / 2, 7);
            list->Dispatch(gx, gy, 1);
        }
        list->SetPipelineState(g_dev.pso_fg_spread.Get());
        static_assert(kFgSpread % 2 == 1);  // the last one writes what stays
        for (UINT i = 0; i < kFgSpread; ++i) {
            list->ResourceBarrier(1, &order);
            list->SetComputeRoot32BitConstant(0, i % 2, 7);
            list->Dispatch(gx, gy, 1);
        }
        fix.tracked = qpc_now();
        ++g_fg_hud_tracked;
    }
    if (measure || track) {
        list->ResourceBarrier(1, &order);
        list->SetPipelineState(g_dev.pso_fg_mend.Get());
        list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    }
    if (measure) barrier(list, fix.steps.Get(), ua, D3D12_RESOURCE_STATE_COPY_DEST);
    for (auto& barrier : b) std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(barriers, b);
    e.ticket = mark_copy(marker.Get(), kDepthEntries + k);
    e.paired = paired;
    e.read_until = 0;
    e.time = 0;  // until it is published
    ++g_fg_hud_copies;
    fix.tag = ui;
    fix.ui = g_settings.hud_repair ? repaired : nullptr;
    fix.time = qpc_now();
    out.slot = k;
    out.ui = fix.ui.Get();
    return out;
}

void Warp::publish_fg_hud(int slot, uint32_t index, bool matched) {
    if (slot < 0) return;
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    auto& e = g_fg_hud[slot];
    if (!e.scene) return;  // released meanwhile
    e.index = index;
    e.matched = matched;
    e.time = qpc_now();
}

ID3D12Resource* Warp::repaired_ui(ID3D12Resource* tag) {
    std::lock_guard<std::mutex> lock(g_hud_mutex);
    return tag == g_fg_repair.tag && ms_since(g_fg_repair.time) < 100.0 ? g_fg_repair.ui.Get() : nullptr;
}

void Warp::on_dlss_depth(ID3D12GraphicsCommandList* list, ID3D12Resource* depth, uint32_t bx, uint32_t by, uint32_t w, uint32_t h,
                         bool inverted, int64_t camera_qpc, const DlssMotion& motion) {
    note_ngx_list(list);
    // The weapon mask reads it, and the warp when the game tags no depth for Streamline.
    const bool tagged = ms_since(g_sl_depth_qpc.load()) <= 1000.0 ||
                        (g_settings.fg_support && ms_since(g_snapshot_depth_qpc.load()) <= 1000.0);
    const bool wanted = g_settings.weapon_mask || (g_settings.use_depth && (camera_qpc || !tagged));
    if (!g_settings.enabled || !wanted || !list || !depth) return;
    std::shared_lock<std::shared_mutex> dev_lock(g_dev_lock, std::try_to_lock);
    if (!dev_lock.owns_lock() || !g_dev.ready.load(std::memory_order_acquire) || g_dev.removed.load()) return;
    const D3D12_COMMAND_LIST_TYPE type = list->GetType();
    if (type != D3D12_COMMAND_LIST_TYPE_DIRECT && type != D3D12_COMMAND_LIST_TYPE_COMPUTE) return;
    {
        ComPtr<ID3D12Device> d;
        if (FAILED(list->GetDevice(IID_PPV_ARGS(&d))) || d.Get() != g_dev.dev.Get()) return;
    }
    const D3D12_RESOURCE_DESC dd = depth->GetDesc();
    const DXGI_FORMAT srv = depth_srv_format(dd.Format);
    if (srv == DXGI_FORMAT_UNKNOWN || dd.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dd.SampleDesc.Count != 1 ||
        dd.DepthOrArraySize != 1 || (dd.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return;
    // A feature created before the hook may have neither creation dimensions
    // nor an evaluation subrect. Only infer a complete, uncropped texture.
    if (!w && !h && !bx && !by) {
        w = uint32_t(dd.Width);
        h = dd.Height;
    }
    if (!w || !h) return;
    if (uint64_t(bx) + w > dd.Width || uint64_t(by) + h > dd.Height) return;

    ComPtr<ID3D12GraphicsCommandList2> marker_list;
    if (g_dev.depth_marker_support & (1u << unsigned(type))) list->QueryInterface(IID_PPV_ARGS(&marker_list));
    std::lock_guard<std::mutex> lock(g_depth_mutex);
    const int k = free_depth_slot(g_dev.fence->GetCompletedValue());
    if (k < 0) {
        ++g_depth_busy;
        return;
    }
    DepthEntry& e = g_depth[k];
    if (!e.tex || e.tex_w < w || e.tex_h < h) {
        bury(std::move(e.tex));
        bury(std::move(e.flow));
        bury(std::move(e.vectors));
        e = DepthEntry{};
        e.tex = make_texture(uint32_t(dd.Width), dd.Height, kDepthCopyFormat, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kNpsr,
                             L"Reflex2Warp depth copy");
        if (!e.tex) return;
        e.tex_w = uint32_t(dd.Width);
        e.tex_h = dd.Height;
    }
    // A marked copy owns a fixed descriptor block until its GPU ticket arrives.
    // Keep the legacy rotation separate on lists without immediate writes.
    static_assert(kDepthEntries < kDepthSets);
    const UINT block = marker_list ? UINT(k) : kDepthEntries + g_depth_set_next++ % (kDepthSets - kDepthEntries);
    const UINT set = kDepthBase + block * kDepthSetSize;
    write_srv(set + 0, depth, srv);
    write_uav(set + 4, e.tex.Get(), kDepthCopyFormat);
    struct {
        uint32_t w, h, bx, by, mw, mh, mx, my;
        float sx, sy;
        uint32_t grid, every;
    } c{w, h, bx, by};
    static_assert(sizeof(c) == 12 * sizeof(uint32_t));
    e.has_flow = e.has_vectors = false;
    e.reset = motion.reset;
    e.eval_qpc = qpc_now();
    DXGI_FORMAT mv_format = DXGI_FORMAT_R16G16_FLOAT;
    D3D12_RESOURCE_DESC md{};
    if (motion.texture && !camera_qpc && !motion.reset && w >= kFlowCols && h >= kFlowRows) {
        md = motion.texture->GetDesc();
        // DLSS SR takes floating-point vectors. The backing allocation can be typeless.
        const auto view_format = md.Format == DXGI_FORMAT_R16G16_TYPELESS ? DXGI_FORMAT_R16G16_FLOAT :
                                 md.Format == DXGI_FORMAT_R32G32_TYPELESS ? DXGI_FORMAT_R32G32_FLOAT : md.Format;
        const UINT mw = motion.width ? motion.width : UINT(md.Width);
        const UINT mh = motion.height ? motion.height : md.Height;
        const auto scale_ok = [](float s, UINT extent) {
            return std::isfinite(s) && std::fabs(s) > 1e-8f && std::fabs(s) <= 4.0f * extent;
        };
        if (md.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && md.DepthOrArraySize == 1 && md.SampleDesc.Count == 1 &&
            !(md.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
            (view_format == DXGI_FORMAT_R16G16_FLOAT || view_format == DXGI_FORMAT_R32G32_FLOAT) &&
            mw >= kFlowCols && mh >= kFlowRows && uint64_t(motion.x) + mw <= md.Width && uint64_t(motion.y) + mh <= md.Height &&
            std::fabs((double(mw) * h) / (double(mh) * w) - 1.0) < 0.05 &&
            scale_ok(motion.scale_x, mw) && scale_ok(motion.scale_y, mh)) {
            if (motion.grid && !e.flow) e.flow = make_buffer(kFlowBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                             D3D12_RESOURCE_STATE_COMMON, L"Reflex2Warp DLSS motion samples");
            e.has_flow = motion.grid && e.flow;
            const bool every = motion.every && first_person();
            if (every && !e.vectors) e.vectors = make_texture(e.tex_w, e.tex_h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                                                              kNpsr, L"Reflex2Warp DLSS motion vectors");
            e.has_vectors = every && e.vectors;
            if (e.has_flow || e.has_vectors) {
                mv_format = view_format;
                c.grid = e.has_flow;
                c.every = e.has_vectors;
                c.mw = mw;
                c.mh = mh;
                c.mx = motion.x;
                c.my = motion.y;
                c.sx = motion.scale_x / float(mw);
                c.sy = motion.scale_y / float(mh);
            }
        }
    }
    write_srv(set + 1, e.has_flow || e.has_vectors ? motion.texture : nullptr, mv_format);
    write_uav_raw(set + 5, e.has_flow ? e.flow.Get() : nullptr, kFlowBytes);
    write_uav(set + 6, e.has_vectors ? e.vectors.Get() : nullptr, DXGI_FORMAT_R16G16_FLOAT);

    t_own_commands = true;
    ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
    list->SetDescriptorHeaps(1, heaps);
    list->SetComputeRootSignature(g_dev.cs_rs.Get());
    list->SetPipelineState(g_dev.pso_depth_copy.Get());
    list->SetComputeRoot32BitConstants(0, 12, &c, 0);
    list->SetComputeRootDescriptorTable(1, gpu_at(set + 0));
    list->SetComputeRootDescriptorTable(2, gpu_at(set + 4));
    if (e.has_flow) barrier(list, e.flow.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    barrier(list, e.tex.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    if (e.has_vectors) barrier(list, e.vectors.Get(), kNpsr, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    list->Dispatch((w + 15) / 16, (h + 15) / 16, 1);
    barrier(list, e.tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    if (e.has_vectors) barrier(list, e.vectors.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kNpsr);
    if (e.has_flow) barrier(list, e.flow.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
    e.ticket = marker_list ? mark_copy(marker_list.Get(), k) : 0;
    e.read_until = 0;
    t_own_commands = false;

    e.w = w;
    e.h = h;
    e.inverted = inverted;
    e.frame = g_presents.load();
    e.camera_qpc = camera_qpc;
    e.has_after = hooks::present_frame(e.after_present, true);
    g_depth_latest = k;
    // A reset often arrives on the first evaluation with no motion data. Log the
    // first usable grid as well, even when it comes just after the reset.
    static int64_t last_inputs = 0;  // under g_depth_mutex
    static bool logged_grid = false;
    if (!camera_qpc && !tagged && g_settings.use_depth &&
        (!last_inputs || ((e.has_flow || e.has_vectors) && !logged_grid) || ms_since(last_inputs) >= 15000.0)) {
        last_inputs = e.eval_qpc;
        logged_grid = e.has_flow || e.has_vectors;
        logf(Log::info, "DLSS depth %ux%u format %d, reversed %d, motion texture %ux%u format %d, region %ux%u, "
             "scale %.4f/%.4f, motion grid %d, every vector %d, reset %d",
             w, h, int(dd.Format), int(inverted), UINT(md.Width), md.Height, int(md.Format), c.mw, c.mh,
             motion.scale_x, motion.scale_y, int(e.has_flow), int(e.has_vectors), int(motion.reset));
    }
}

void Warp::on_present(reshade::api::command_queue* queue, reshade::api::swapchain* swapchain) {
    const uint64_t frame = g_presents.load();
    struct Advance {
        ~Advance() { g_presents.fetch_add(1); }
    } advance;
    reshade::api::device* rdev = swapchain ? swapchain->get_device() : nullptr;
    if (!rdev || !queue || rdev->get_api() != reshade::api::device_api::d3d12) return;

    hooks::poll();
    camera::poll_controllers();
    track_fg();
    dig(frame);
    if (frame % 120 == 0) g_latewarp_dll = GetModuleHandleW(L"nvngx_latewarp.dll") != nullptr;
    {
        const int64_t now = qpc_now();
        // A burst of closely spaced generated presents skews averages of reciprocal intervals.
        static int64_t start = now;
        static bool fg = g_fg.on;
        static unsigned frames = 0, pictures = 0;
        const double ms = qpc_ms(now - start);
        if (fg != g_fg.on || ms > 2000.0) {
            fg = g_fg.on;
            start = now;
            frames = pictures = 0;
            g_game_fps = g_picture_fps = 0;
        } else if (ms >= 1000.0) {
            g_game_fps = float(frames * 1000.0 / ms);
            g_picture_fps = float(pictures * 1000.0 / ms);
            start = now;
            frames = pictures = 0;
        }
        ++pictures;
        if (!fg || (g_fg.by_index && g_fg.cadence.place == 0)) ++frames;
    }

    int64_t mx = 0, my = 0;
    g_input.read_consumed(mx, my, &g_hist_lx[frame % 32], &g_hist_ly[frame % 32]);
    g_hist_x[frame % 32] = mx;
    g_hist_y[frame % 32] = my;
    g_hist_qpc[frame % 32] = qpc_now();

    const bool foreground = is_foreground();
    if (foreground) handle_keys();
    g_ahead.share = g_settings.draw_ahead;
    g_ahead.vertical = g_settings.draw_vertical;
    g_ahead.calibrating = g_calibrating;
    g_ahead.follows = camera::follows_mouse() == 1;
    log_camera_changes();
    {
        // The measured sensitivity is kept for the next start (written at most every 10 seconds).
        static int64_t last_save = 0;
        if (ms_since(last_save) > 10000.0 && camera::take_sensitivity_update()) {
            last_save = qpc_now();
            save_settings();
            const camera::Sensitivity m = camera::measured();
            logf(Log::info, "sensitivity measured from the game's camera: %.5f deg per count horizontally (%d stretches), %.5f vertically (%d, %s)",
                 std::fabs(m.yaw), m.yaw_samples, std::fabs(m.pitch), m.pitch_samples, m.pitch > 0.0f ? "inverted" : "not inverted");
        }
    }

    // A capture scheduled for reshade_present that never came: capture in this event from now on
    // (ReShade skips its part of the present while it is not initialised, for example).
    if (g_capture.pending) {
        g_capture.pending = false;
        if (++g_capture.missed >= 3 && !g_capture.in_present) {
            g_capture.in_present = true;
            g_capture.again = 0;
            logf(Log::warning, "ReShade's present event after its overlay does not arrive; capturing before ReShade's effects");
        }
    }
    if (g_capture.probe) {
        g_capture.probe = false;
        g_capture.again = 0;
    }

    WarpStatus st;
    if (g_reset_requested.exchange(false)) {
        logf(Log::info, "the game created a new device; recreating the add-on's objects");
        teardown();
    }
    if (g_dev.removed.load()) return;

    const bool overlay_mode = update_presentation_mode(g_settings.present_mode != 0);

    ID3D12Resource* bb = reinterpret_cast<ID3D12Resource*>(swapchain->get_current_back_buffer().handle);
    if (!bb) return;
    const D3D12_RESOURCE_DESC bbd = bb->GetDesc();
    st.width = uint32_t(bbd.Width);
    st.height = bbd.Height;
    g_capture.sdr = dxgi_space(swapchain->get_color_space(), bbd.Format) == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (overlay_mode) publish_target(swapchain, bbd);

    if (const char* skip = skip_reason(foreground)) {
        if (overlay_mode) hide_overlay(skip);
        // Opening ReShade pauses capture. Keep the last view and mask sources visible in its panel.
        if (g_settings.enabled) {
            std::lock_guard<std::mutex> lock(g_status_mutex);
            st.pivot = g_status.pivot;
            st.pivot_side = g_status.pivot_side;
            st.pivot_up = g_status.pivot_up;
            st.depth_pivot = g_status.depth_pivot;
            st.movement_warped = g_status.movement_warped;
            st.direct_camera = g_status.direct_camera;
            st.ue4_camera = g_status.ue4_camera;
            st.direct_matched = g_status.direct_matched;
            st.relative_depth = g_status.relative_depth;
            st.background_motion = g_status.background_motion;
            if (g_settings.hud_enable && g_status.fg_on == g_fg.on && overlay_mode == g_status.overlay_mode) {
                st.hud_source = g_status.hud_source;
                st.hud_match = g_status.hud_match;
                st.hud_stale = g_status.hud_stale;
                st.fg_native_ui = g_status.fg_native_ui;
                st.fg_paired_ui = g_status.fg_paired_ui;
                st.fg_reused_ui = g_status.fg_reused_ui;
                st.hud_guarded = g_status.hud_guarded;
            }
            if (st.direct_camera || st.relative_depth ||
                (g_fg.on == g_status.fg_on && overlay_mode == g_status.overlay_mode && g_status.camera_match)) {
                st.depth_source = g_status.depth_source;
                st.depth_seen = g_status.depth_seen;
                st.depth_match = g_status.depth_match;
                st.camera_match = g_status.camera_match;
                st.pitch_deg = g_status.pitch_deg;
                st.vfov_deg = g_status.vfov_deg;
                st.sens_yaw = g_status.sens_yaw;
                st.sens_pitch = g_status.sens_pitch;
                std::memcpy(st.sens_source, g_status.sens_source, sizeof(st.sens_source));
            }
            if (character_protection(g_settings)) {
                st.character_mask = g_status.character_mask;
                st.character_motion = g_status.character_motion;
            }
        }
        std::snprintf(st.state, sizeof(st.state), "%s", skip);
        publish(st, frame);
        return;
    }
    if (bbd.SampleDesc.Count != 1 || !bbd.Width || !bbd.Height) {
        if (overlay_mode) hide_overlay("unsupported back buffer");
        std::snprintf(st.state, sizeof(st.state), "unsupported back buffer (multisampled)");
        publish(st, frame);
        return;
    }
    if (!init_device(reinterpret_cast<ID3D12Device*>(rdev->get_native()), st.state, sizeof(st.state))) {
        if (overlay_mode) hide_overlay(st.state);
        publish(st, frame);
        return;
    }

    if (overlay_mode) {
        start_presenter();
        g_capture.frame = frame;
        g_capture.hwnd = static_cast<HWND>(swapchain->get_hwnd());
        if (g_capture.in_present) {
            capture_for_presenter(queue, bb, frame, st);
            publish(st, frame);
            g_capture.probe = true;
            return;
        }
        // Captured in reshade_present, after ReShade's effects and overlay are in the back buffer.
        g_capture.pending = true;
        return;
    }

    warp_in_band(queue, bb, frame, st);
    publish(st, frame);
}

void Warp::on_reshade_present(reshade::api::effect_runtime* runtime) {
    if (!runtime || static_cast<HWND>(runtime->get_hwnd()) != g_capture.hwnd) return;
    if (g_capture.probe) {
        // This frame was captured in the present event already.
        g_capture.probe = false;
        if (++g_capture.again >= 3) {
            g_capture.in_present = false;
            g_capture.missed = 0;
            logf(Log::info, "ReShade's present event after its overlay arrives again; capturing there");
        }
        return;
    }
    if (!g_capture.pending) return;
    g_capture.pending = false;
    g_capture.missed = 0;
    reshade::api::command_queue* queue = runtime->get_command_queue();
    auto* bb = reinterpret_cast<ID3D12Resource*>(runtime->get_current_back_buffer().handle);
    WarpStatus st;
    if (queue && bb && g_dev.ready.load()) {
        capture_for_presenter(queue, bb, g_capture.frame, st);
    } else {
        std::snprintf(st.state, sizeof(st.state), "no back buffer to capture");
    }
    publish(st, g_capture.frame);
}

}  // namespace r2w
