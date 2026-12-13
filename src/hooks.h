#pragma once
// Hooks into the game's own NVIDIA libraries (installed with MinHook once each library is loaded):
//
//  * _nvngx.dll (the driver's NGX core): NVSDK_NGX_D3D12_CreateFeature / EvaluateFeature. Every DLSS
//    evaluation hands over the frame's depth buffer (copied for the warp), and DLSS Frame Generation
//    evaluations tell that frame generation is on (Frame Warp cannot be combined with it).
//    The add-on's own Latewarp feature is created on the game's NGX context with the same exports.
//  * sl.interposer.dll (Streamline, when the game uses it): slSetTag / slSetTagForFrame for the depth
//    and HUD-less picture a game hands over for frame generation, slSetConstants for its camera
//    (see camera.h). Frame tokens tell which frame a tag or camera belongs to.
//  * nvapi64.dll: NvAPI_D3D_SetLatencyMarker, the NVIDIA Reflex markers. SIMULATION_START /
//    INPUT_SAMPLE say when the game read the mouse for a frame, PRESENT_START which frame is presented.
#include "common.h"
#include <atomic>
#include <mutex>

struct ID3D12GraphicsCommandList;
struct ID3D12Resource;
struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

namespace r2w::hooks {

bool init();      // MinHook
void shutdown();  // disables every hook
void poll();      // installs hooks for libraries loaded since the last call (present thread)

// NGX entry points, the originals (callable whether or not they are hooked). nullptr until _nvngx.dll is loaded.
struct NgxApi {
    int (*allocate_parameters)(NVSDK_NGX_Parameter** out) = nullptr;
    int (*destroy_parameters)(NVSDK_NGX_Parameter* params) = nullptr;
    int (*create_feature)(ID3D12GraphicsCommandList* list, int feature, NVSDK_NGX_Parameter* params, NVSDK_NGX_Handle** out) = nullptr;
    int (*evaluate_feature)(ID3D12GraphicsCommandList* list, const NVSDK_NGX_Handle* handle, const NVSDK_NGX_Parameter* params,
                            void* progress_callback) = nullptr;
    int (*release_feature)(NVSDK_NGX_Handle* handle) = nullptr;
};
const NgxApi* ngx();
// Held around every NGX create / evaluate call, the game's and the add-on's, so that the add-on's
// calls on the present thread never run inside NGX at the same time as a game render thread's.
std::recursive_mutex& ngx_mutex();
// The add-on's own Latewarp handle: its evaluations pass through the hook untouched.
void set_own_handle(const NVSDK_NGX_Handle* handle);

struct Info {
    std::atomic<bool> ngx_hooked{false}, sl_hooked{false}, marker_hooked{false};
    std::atomic<int64_t> dlss_qpc{0};        // last DLSS (super resolution / ray reconstruction) evaluation
    std::atomic<int64_t> fg_qpc{0};          // last DLSS frame generation evaluation with interpolation on
    std::atomic<int64_t> marker_qpc{0};      // last Reflex marker
    std::atomic<int64_t> constants_qpc{0};   // last Streamline constants with a camera
    std::atomic<int64_t> sl_hudless_qpc{0};  // last Streamline HUD-less tag
    std::atomic<uint64_t> dlss_calls{0}, fg_calls{0}, marker_calls{0}, sl_tag_calls{0}, sl_constants_calls{0};
    std::atomic<int> dlss_depth_inverted{-1};  // from the DLSS create flags (-1 unknown)
    // From the game's Streamline constants.
    std::atomic<float> sl_vfov{0.0f};     // vertical field of view, radians
    std::atomic<float> sl_aspect{0.0f};
    std::atomic<float> sl_pitch{0.0f};    // camera pitch, radians (up positive)
    std::atomic<int> sl_depth_inverted{-1};
    std::atomic<int> sl_up_axis{-1};      // 1 = Y up, 2 = Z up
    std::atomic<bool> sl_has_markers{false};
    std::atomic<bool> sl_frame_tokens{false};  // tags and constants come with frame tokens
    // Reflex markers that are not the game's: PRESENT_START of no frame it started (another swap chain's
    // presents), and any set on the add-on's own threads (its overlay's presents). Ignored.
    std::atomic<uint64_t> foreign_present_markers{0}, own_thread_markers{0};
};
extern Info g_info;

// The add-on's own threads (the presenter): Reflex markers set on them are not the game's (a component that hooks
// every swap chain's Present may send markers for the overlay's presents) and are ignored.
void ignore_markers_on_this_thread();

// The frame being presented (from its PRESENT_START marker: the one set on the calling thread, the game's present
// thread, else the newest of a frame the game started) and the mouse counts at the moment the game read its
// input for it (SIMULATION_START, or INPUT_SAMPLE when the game sends that).
bool frame_reference(int64_t& acc_x, int64_t& acc_y, uint64_t& frame_id, int64_t* qpc = nullptr);

// The mouse counts (and when they were read) at the input marker of the frame with this index (the
// Streamline frame token), if it is among the recent ones.
bool frame_ref(uint32_t index, int64_t& acc_x, int64_t& acc_y, int64_t& qpc);

// The index of the frame being presented (its PRESENT_START marker, the same number as its Streamline
// frame token), when the game sends Reflex markers.
bool present_frame(uint32_t& index);

// Where nvngx_dlss.dll was loaded from (the folder nvngx_latewarp.dll has to go to), or empty.
const wchar_t* dlss_folder();

}  // namespace r2w::hooks
