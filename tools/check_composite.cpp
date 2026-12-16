// Exercise the actual capture and composition passes on synthetic D3D12 textures.
// No game, ReShade runtime, hooks or NGX feature are started.
#include "../src/warp.cpp"
#include "../src/camera_input.h"
#include <DirectXPackedVector.h>
#include <d3d12sdklayers.h>

namespace r2w {
HMODULE self_module() { return GetModuleHandleW(nullptr); }
void logf(Log, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::puts("");
}
}  // namespace r2w

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "Composite test failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

// Sideways camera motion, an off-centre foreground, a floor crossing the pivot distance, and a static post.
// A second piece moves with the camera against a wall at the same depth: only its vectors distinguish it.
static int check_character(ID3D12CommandQueue* queue) {
    using namespace r2w;
    constexpr UINT w = 256, h = 144, pitch = w * 4, stride = h * pitch;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Picture");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Depth");
    auto depth_stencil = make_texture(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                                      dest, L"Transient depth and stencil");
    auto mv = make_texture(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Motion");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Foreground test input");
    auto readback = make_buffer(w * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Mask readback");
    REQUIRE(back && depth && depth_stencil && mv && upload && readback);
    const auto desc = depth_stencil->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT plane{};
    g_dev.dev->GetCopyableFootprints(&desc, 0, 1, 0, &plane, nullptr, nullptr, nullptr);
    REQUIRE(plane.Footprint.RowPitch == pitch && plane.Footprint.Height == h);
    void* ptr = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
    auto* data = static_cast<float*>(ptr);
    auto* flow = reinterpret_cast<DirectX::PackedVector::XMHALF2*>(data + 2 * w * h);
    const auto body = [](UINT x, UINT y) { return x >= 77 && x < 109 && y >= 42 && y < 117; };
    const auto detail = [](UINT x, UINT y) { return x >= 112 && x < 124 && y >= 20 && y < 33; };
    const auto post = [](UINT x, UINT y) { return x >= 172 && x < 181 && y >= 42 && y < 103; };
    const auto wide = [](UINT x, UINT y) { return x >= 48 && x < 208 && y >= 87 && y < 103; };
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const UINT k = y * w + x;
            const bool moving = body(x, y) || detail(x, y);
            const float z = moving || post(x, y) || y < 36 ? 3.5f : y >= 104 ? 8.0f - (y - 104) * 0.14f : 14.0f;
            data[k] = 0.0f;
            data[w * h + k] = 0.1f / z;
            flow[k] = DirectX::PackedVector::XMHALF2(moving ? 0.0f : 2.0f * data[w * h + k] * w, 0.0f);
        }
    upload->Unmap(0, nullptr);
    g_settings.hud_enable = false;
    g_settings.pivot_mode = 2;
    g_settings.pivot_distance = 3.5f;
    g_settings.warp_movement_third_person = true;
    g_overlay_mode = true;
    REQUIRE(ensure_inband_textures());
    enum Mode { vectors, zero_vectors, wrong_frame, reset, off, turns_only, no_depth, fg, cached, stale, first_person, in_game,
                volatile_fg, volatile_last = volatile_fg + 5, no_pivot,
                direct_depth, direct_mismatch, warm, locked = warm + 2, without_hud = locked + kSlots,
                shoulder, between_columns = shoulder + 2, reacquired = between_columns + 5, cut = reacquired + 2 };
    const auto narrow = [](int picture, UINT x, UINT y) {
        // Visible in depth at all times, briefly between two of the sparse probe columns.
        const UINT start = picture < between_columns ? 120 : picture < reacquired ? 124 : 132;
        return x >= start && x < start + 4 && y >= 74 && y < 102;
    };
    int64_t direct_start = 0;
    for (int mode = vectors; mode <= cut; ++mode) {
        const bool transient = mode >= volatile_fg && mode <= volatile_last;
        g_fg.on = mode == fg || mode == cached || mode == stale || transient;
        g_fg.by_index = true;
        g_fg.index = transient ? volatile_fg + 10 : mode == cached ? fg + 10 : mode == stale ? fg + 11 : mode + 10;
        g_fg.cadence.next(g_fg.index);
        g_overlay_mode = (mode != in_game && !g_fg.on) || (transient && mode >= volatile_fg + 3);
        g_settings.present_mode = g_overlay_mode ? 1 : 0;
        g_settings.protect_character = mode != off;
        g_settings.warp_movement_third_person = mode != turns_only;
        g_settings.use_depth = mode != no_depth;
        g_settings.pivot_mode = mode == first_person ? 1 : (mode == no_pivot || mode >= warm) ? 0 : 2;
        g_presents = mode;
        SlTag t{};
        t.has_index = t.until_present = true;
        t.index = g_fg.index;
        t.resource = depth.Get();
        t.state = kAllSrv;
        if (!transient && mode != cached && mode != stale && mode < direct_depth) {
            g_warp.on_sl_tag(t);
            t.type = 1;
            t.resource = mv.Get();
            if (mode == wrong_frame) ++t.index;
            g_warp.on_sl_tag(t);
        }
        Prep p{};
        p.frame = mode;
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st;
        REQUIRE(begin_frame(p, st));
        if (transient) {
            REQUIRE(p.depth_match == 2 && p.fg_depth_cached == (mode != volatile_fg));
            if (!p.fg_depth_cached) REQUIRE(p.sl_depth.snapshot && p.sl_depth.res.Get() != depth.Get());
        }
        if (mode >= direct_depth) {
            REQUIRE(p.cam_match == 1 && current_direct_camera(p));
            REQUIRE((p.depth_tex != nullptr) == (mode != direct_mismatch));
            if (mode >= warm) {
                REQUIRE(p.depth_pivot == (mode >= locked && mode < cut));
                if (p.depth_pivot) REQUIRE(std::fabs(p.orbit - 3.5f) < 0.001f);
                if (mode == reacquired) REQUIRE(g_frame.depth_pivot.last - g_frame.depth_pivot.confirmed >= 5 * (qpc_freq() / 32));
                if (mode == reacquired + 1) REQUIRE(g_frame.depth_pivot.last == g_frame.depth_pivot.confirmed);
                if (mode != without_hud) {
                    p.hudless = g_frame.hud[0].Get();
                    p.hud_source = HudSource::streamline;
                    p.hud_match = 2;
                }
            }
        } else {
            p.cam_match = 2;
            p.cam.has_index = p.cam.depth_ok = true;
            p.cam.index = g_fg.index;
            p.cam.motion_ok = mode != reset;
            p.cam.lin_b = 0.1f;
            p.cam.mv_scale[0] = 1.0f / w;
            p.cam.mv_scale[1] = 1.0f / h;
            for (int i = 0; i < 16; i += 5) p.cam.clip_to_prev[i] = 1.0f;
            p.cam.clip_to_prev[8] = 4.0f;
        }
        auto* list = p.L;
        if (mode == warm) {
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            data = static_cast<float*>(ptr);
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x)
                if (wide(x, y)) data[w*h + y*w + x] = 0.1f / 3.5f;
            upload->Unmap(0, nullptr);
        }
        if (mode >= without_hud && mode < cut) {
            REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
            data = static_cast<float*>(ptr);
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x)
                data[w*h + y*w + x] = 0.1f / (narrow(mode + 1, x, y) ? 3.5f : 14.0f);
            upload->Unmap(0, nullptr);
        }
        const auto fill = [&](ID3D12Resource* r, UINT offset, UINT row, D3D12_RESOURCE_STATES state) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = offset;
            if (r == depth_stencil.Get()) from.PlacedFootprint.Footprint = plane.Footprint;
            else from.PlacedFootprint.Footprint = {r->GetDesc().Format, w, h, 1, row};
            to.pResource = r;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, r, dest, state);
        };
        fill(back.Get(), 0, pitch, D3D12_RESOURCE_STATE_PRESENT);
        if (mode >= warm && p.hudless) {
            barrier(list, p.hudless, kNpsr, dest);
            fill(p.hudless, 0, pitch, kNpsr);
        }
        fill(depth.Get(), transient ? 0 : stride, pitch, kAllSrv);
        fill(mv.Get(), mode == zero_vectors || transient ? 0 : 2 * stride, pitch, kAllSrv);
        if (mode == in_game) {
            // Next frame's volatile tags. Both originals are overwritten before
            // the first of six presents. Only the tagged copies have valid pixels.
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = volatile_fg + 10;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            fill(depth_stencil.Get(), stride, pitch, kNpsr);
            for (int duplicate = 0; duplicate <= kSlots; ++duplicate) g_warp.on_sl_tag(tag);
            int used = 0;
            for (const auto& e : g_tags_depth.e) if (e.snapshot) ++used;
            REQUIRE(used == 1);
            barrier(list, depth_stencil.Get(), kNpsr, dest);
            fill(depth_stencil.Get(), 0, pitch, kNpsr);
            tag.resource = mv.Get();
            tag.type = 1;
            tag.state = kAllSrv;
            g_warp.on_sl_tag(tag);
            hooks::g_info.fg_qpc = 0;
        }
        if (mode == volatile_fg) {
            // The current slot is already reserved by begin_frame. Neither a late
            // duplicate with overwritten pixels nor a full ring can replace it.
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = g_fg.index;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            // Deliver one later tag early. Only the first token is old enough
            // for reuse when the missing token arrives, and it is still in use.
            for (int i = 1; i < kSlots; ++i) {
                tag.index = g_fg.index + i + (i == kSlots - 1);
                REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            }
            tag.index = g_fg.index + kSlots - 1;
            REQUIRE(!snapshot_fg_tag(g_tags_depth, tag));
            REQUIRE(p.sl_depth.read_until == g_dev.fence_next + 1);
            hooks::g_info.fg_qpc = 0;
        }
        if (mode == volatile_fg + 1) {
            hooks::g_info.fg_qpc = qpc_now();
            SlTag tag{};
            tag.has_index = true;
            tag.index = g_fg.index + kSlots - 1;
            tag.state = kNpsr;
            tag.list = list;
            tag.resource = depth_stencil.Get();
            REQUIRE(snapshot_fg_tag(g_tags_depth, tag));
            hooks::g_info.fg_qpc = 0;
        }
        Set& out = g_frame.sets[0];
        auto* mask = g_overlay_mode ? out.mask.Get() : g_frame.mask.Get();
        if (g_overlay_mode)
            record_common(p, out.ui.Get(), mask, out.depth.Get(), dest);
        else
            record_common(p, g_frame.ui.Get(), mask, g_frame.depth.Get(), dest);
        if (mode >= warm) {
            REQUIRE(p.slot->probe_qpc == p.cam.qpc);
            REQUIRE(p.slot->stats_pending == (mode != without_hud));
            if (mode == without_hud) REQUIRE(g_last_coverage == 0);
        }
        if (mode >= no_pivot && mode < cut) {
            // The next present has a direct RR camera and a stale Streamline depth tag.
            // A second DLSS evaluation must not replace the depth of the paired camera.
            camera::FrameCam f;
            f.ngx = f.orientation_ok = f.position_ok = f.depth_ok = true;
            f.fwd[1] = f.right[0] = f.up[2] = 1;
            f.up_axis = 2;
            f.near_dist = f.lin_b = 0.1f;
            // GPU setup and the preceding mask tests are outside this camera sequence.
            if (mode == no_pivot) direct_start = qpc_now();
            f.qpc = direct_start + (mode - no_pivot) * qpc_freq() / 32;
            f.vfov = mode == cut - 1 ? 0.45f : 0.9f;
            g_presents = f.present = mode + 1;
            camera::on_constants(f);
            if (mode != direct_depth) g_warp.on_dlss_depth(list, depth.Get(), 0, 0, w, h, true, f.qpc);
            g_warp.on_dlss_depth(list, depth.Get(), 0, 0, w / 2, h / 2, true, f.qpc + 1);
        }
        if (mode == direct_depth) REQUIRE(p.depth_source == DepthSource::dlss && p.depth_w == w && p.depth_h == h);
        if (mode == direct_mismatch) REQUIRE(p.depth_source == DepthSource::none);
        barrier(list, depth.Get(), kAllSrv, dest);
        barrier(list, mv.Get(), kAllSrv, dest);
        // A camera that only turns around the character keeps it out of the warp too.
        const bool active = mode <= reset || mode == turns_only || g_fg.on || mode == in_game || mode == direct_depth ||
                            (mode >= locked && mode < cut);
        const bool motion = mode == vectors || mode == turns_only || mode == fg || mode == cached || mode == in_game || transient;
        REQUIRE(p.character_mask == active && p.character_motion == (motion || mode == zero_vectors));
        REQUIRE(p.masked == (active || mode == first_person));
        REQUIRE((p.slot->held[5] != nullptr) ==
                (mode == vectors || mode == zero_vectors || mode == turns_only || mode == fg || mode == in_game || mode == volatile_fg));
        if (active) {
            barrier(list, mask, kAllSrv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = mask;
            to.pResource = readback.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {kMaskFormat, w, h, 1, w};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, mask, D3D12_RESOURCE_STATE_COPY_SOURCE, kAllSrv);
        }
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        if (active) {
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    const bool actual = static_cast<const uint8_t*>(ptr)[y * w + x] != 0;
                    bool expected = false;
                    for (int j = -1; j <= 1; ++j)
                        for (int i = -1; i <= 1; ++i)
                            expected |= mode >= shoulder ? narrow(mode, x + i, y + j) :
                                body(x + i, y + j) || (motion ? detail(x + i, y + j) : post(x + i, y + j)) ||
                                (mode >= locked && wide(x + i, y + j));
                    if (actual != expected) std::fprintf(stderr, "mask mode %d pixel %u,%u\n", mode, x, y);
                    REQUIRE(actual == expected);
                }
            readback->Unmap(0, nullptr);
        }
        if (mode == volatile_last) {
            REQUIRE(g_snapshot_depth_qpc.load() != 0);
            track_fg();
            REQUIRE(!g_fg.on && !g_snapshot_depth_qpc.load());
            for (const auto* ring : {&g_tags_depth, &g_tags_motion})
                for (const auto& e : ring->e) REQUIRE(!e.snapshot);
        }
    }
    g_settings = Settings{};
    g_overlay_mode = false;
    g_fg = {};
    g_tags_depth = g_tags_motion = {};
    std::puts("Character mask OK: no FG, motion, depth fallback, off, turns only, first person, FG, cached, stale and direct DLSS depth");
    std::puts("6x FG: transient R32G8X24 depth and RG16F motion survived overwrite, six masks match across both paths");
    std::puts("FG tag reuse OK: repeated token, in-flight read, full ring, completed read and FG off");
    std::puts("Depth pivot OK: automatic acquisition, mask pixels, concurrent HUD stats, HUD disabled, five sparse misses, recovery, projection cut");
    return 0;
}

// Feed the same camera history the game supplies without ever moving the mouse.
static int check_game_view() {
    using namespace r2w;
    g_settings = Settings{};
    g_settings.present_mode = 0;
    g_settings.warp_movement_third_person = true;
    g_settings.use_markers = false;
    g_fg = {};
    g_mouse_moved = 0;
    const int64_t dt = qpc_freq() * 30 / 1000;
    const int64_t start = qpc_now() - 6 * dt;
    g_cam_delay = g_show_delay = 3 * dt;  // left over from own presentation
    const auto pose = [&](int frame, float yaw, float x) {
        camera::FrameCam f;
        f.qpc = start + frame * dt;
        f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
        f.index = 1000 + frame;
        f.fwd[0] = std::sin(yaw);
        f.fwd[2] = std::cos(yaw);
        f.right[0] = std::cos(yaw);
        f.right[2] = -std::sin(yaw);
        f.up[1] = 1.0f;
        f.pos[0] = x;
        f.near_dist = 0.1f;
        camera::note_input_activity();  // a gamepad is turning while the mouse rests
        camera::on_constants(f);
        camera::FrameCam saved;
        camera::find(true, f.index, saved);
        CamParams c;
        c.base = camera::pose_of(saved);
        c.ref_qpc = f.qpc;
        c.yaw_per_count = 0.002f;
        c.vfov = 0.6981317f;
        return c;
    };
    Prep p{};
    p.by_index = true;
    p.depth_source = DepthSource::streamline;
    GameTarget target;
    const CamParams a = pose(0, 0, 0);
    g_settings.latency_reduction = 1;  // the newest input (no frame horizon)
    REQUIRE(a.base.ok && game_target(p, a, target) && target.follow && target.move && target.reach == 1);
    g_settings.latency_reduction = 0;
    REQUIRE(game_view(start, a, target, 0, 0).yaw == 0);
    const CamParams b = pose(1, 0.036f, 0.012f);
    const auto v = game_view(start + dt, a, target, 0, 0);
    REQUIRE(std::fabs(v.yaw - 0.036f) < 1e-5f && std::fabs(v.eye[0] - 0.012f) < 1e-5f);
    REQUIRE(g_turn_source.load() == 2);
    REQUIRE(std::fabs(game_view(start + dt, a, target, 5, 0).yaw - 0.01f) < 1e-6f);
    REQUIRE(game_view(start + dt + dt / 2, b, target, 0, 0).yaw > 0.01f);  // extrapolate a stick turn
    REQUIRE(!game_view(start + dt, a, target, 0, 0).sampled);  // live, no FG
    {
        // At 0% a picture without FG follows one game frame of newer input (16.7 ms at most), then the setting's share.
        g_game_fps = 0;
        GameTarget frame;
        REQUIRE(game_target(p, a, frame) && frame.horizon == qpc_freq() / 60 && frame.reach == 0);
        const float share = float(qpc_freq() / 60) / float(dt);
        REQUIRE(std::fabs(game_view(start + dt, a, frame, 0, 0).yaw - 0.036f * share) < 1e-5f);
        REQUIRE(std::fabs(game_view(start + dt / 4, a, frame, 0, 0).yaw - 0.009f) < 1e-5f);  // within the horizon: now
        REQUIRE(!game_view(start + dt, a, frame, 0, 0).sampled);
        g_settings.latency_reduction = 0.5f;
        REQUIRE(game_target(p, a, frame) && frame.reach == 0.5f);
        REQUIRE(std::fabs(game_view(start + dt, a, frame, 0, 0).yaw - 0.036f * (share + 0.5f * (1 - share))) < 1e-5f);
        g_settings.latency_reduction = 0;
        g_game_fps = 120;
        REQUIRE(game_target(p, a, frame) && std::abs(frame.horizon - qpc_freq() / 120) <= 1);
        g_game_fps = 0;
    }
    GameTarget ahead = target;
    ahead.lead = dt / 2;
    REQUIRE(game_view(start + dt, a, ahead, 0, 0).sampled);
    REQUIRE(!game_view(start + 2 * dt, b, ahead, 0, 0).sampled);  // elapsed but still predicted
    REQUIRE(!game_view(start + dt / 4, a, ahead, 0, 0).sampled);
    REQUIRE(presenter_view(start + 4 * dt, a).sampled);
    REQUIRE(!presenter_view(start + 5 * dt, a).sampled);
    REQUIRE(!presenter_view(start + 2 * dt, a).sampled);
    float matrix[32]{}, expected[32]{};
    Slot slot;
    slot.matrix_ptr = matrix;
    slot.cam = a;
    slot.target = target;
    slot.fence_value = 7;
    slot.active = true;
    REQUIRE(latch_slot(slot, 6, start + dt, 0, 0));
    build_matrix(expected, a, v);
    REQUIRE(std::memcmp(matrix, expected, sizeof(matrix)) == 0);
    REQUIRE(!latch_slot(slot, 7, start + 2 * dt, 0, 0) && !slot.active);
    g_settings.follow_game_camera = false;
    REQUIRE(game_target(p, a, target) && !target.follow);
    REQUIRE(game_view(start + dt, a, target, 0, 0).yaw == 0);
    REQUIRE(std::fabs(game_view(start + dt, a, target, 5, 0).yaw - 0.01f) < 1e-6f);
    g_settings.follow_game_camera = true;
    p.depth_source = DepthSource::none;
    REQUIRE(game_target(p, a, target) && !target.move);
    REQUIRE(game_view(start + dt, a, target, 0, 0).eye[0] == 0);
    p.depth_source = DepthSource::streamline;
    const CamParams c = pose(2, 0.072f, 0.024f);
    const int64_t now = start + dt * 3;
    for (const uint32_t n : {2u, 6u}) {
        g_fg = {};
        g_fg.on = g_fg.prev_ok = true;
        g_fg.prev = a;
        g_fg.cadence.size = n;
        float last_yaw = 0;
        for (unsigned i = 0; i < n; ++i) {
            g_fg.cadence.place = i;
            p.generated = g_fg.cadence.generated();
            p.fg_t = g_fg.cadence.fraction();
            CamParams pic = b;
            fg_camera(p, pic);
            REQUIRE(game_target(p, pic, target) && target.lead == dt / n);
            const auto turn = game_view(now, pic, target, 0, 0);
            REQUIRE(turn.sampled);
            REQUIRE(std::fabs(turn.yaw - 0.036f / n) < 1e-4f);
            const float angle = std::atan2(pic.base.fwd[0], pic.base.fwd[2]) + turn.yaw;
            REQUIRE(angle > last_yaw);
            last_yaw = angle;
            REQUIRE(game_view(now + dt, pic, target, 0, 0).yaw == turn.yaw);
            // The presenter's queue age changes by much more than a picture.
            // Neither that delay nor a newer mouse turn should change the first pose.
            REQUIRE(pic.grouped);
            pic.refresh = target;
            pic.first_shown = pic.base.t + qpc_freq() * (i % 2 ? 140 : 60) / 1000;
            g_settings.latency_reduction = 0;
            REQUIRE(presenter_view(pic.first_shown, pic).yaw == 0);
            REQUIRE(!presenter_view(pic.first_shown - 1, pic).valid);
            const auto half = presenter_view(pic.first_shown + target.lead / 2, pic);
            REQUIRE(half.valid && std::fabs(half.yaw - turn.yaw * 0.5f) < 1e-4f);
            REQUIRE(std::fabs(presenter_view(pic.first_shown + 4 * dt, pic).yaw - turn.yaw) < 1e-5f);
            REQUIRE(game_view(now, pic, target, -2000, 500).yaw == turn.yaw);
            g_settings.latency_reduction = 1;
            REQUIRE(std::fabs(presenter_view(pic.first_shown, pic).yaw - turn.yaw) < 1e-5f);
            g_settings.latency_reduction = 0;
            pic.refresh = {};
            REQUIRE(!presenter_view(pic.first_shown + dt, pic).valid);
        }
    }
    g_fg.cadence.place = 6;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.place = 0;
    p.fg_depth_cached = true;
    p.depth_match = 1;
    REQUIRE(game_target(p, b, target) && target.follow && !target.move);
    REQUIRE(game_view(now, b, target, 0, 0).yaw > 0);
    p.depth_match = 2;
    REQUIRE(game_target(p, b, target) && target.move);
    p.fg_depth_cached = false;
    g_settings.follow_game_camera = false;
    camera::record_mouse(start, 0, 0);
    camera::record_mouse(start + dt, 36, 0);
    camera::record_mouse(now, 400, 0);
    REQUIRE(game_target(p, a, target) && !target.follow);
    REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - 0.012f) < 1e-6f);
    REQUIRE(game_view(now, a, target, 400, 0).sampled);
    REQUIRE(!presenter_view(start + dt, a).sampled);  // before the oldest count
    REQUIRE(presenter_view(now + dt, a).sampled);
    REQUIRE(presenter_view(now + 3 * dt, a).sampled);
    REQUIRE(!presenter_view(now + 3 * dt + 1, a).sampled);  // after the newest count
    g_settings.latency_reduction = 1.0f;
    REQUIRE(!presenter_view(now, a).sampled);
    g_settings.latency_reduction = 0.0f;
    g_settings.follow_game_camera = true;
    g_fg.cadence.size = 0;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.size = 1;
    REQUIRE(!game_target(p, b, target));
    g_fg.cadence.size = 6;
    g_fg.prev_ok = false;
    REQUIRE(!game_target(p, b, target));
    g_fg.prev_ok = true;
    g_fg.current.base.pos[0] = 100;
    REQUIRE(!game_target(p, b, target));
    g_fg = {};
    {
        // Without FG the mouse counts one game frame past the picture's input, not the newest ones. A higher
        // setting goes further, within a wider edge budget, and 100% takes the newest counts (largest correction).
        g_settings.follow_game_camera = false;
        REQUIRE(game_target(p, a, target) && !target.follow && target.reach == 0);
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - 0.04f) < 1e-6f);  // 20 of the 36 counts by 16.7 ms
        g_settings.latency_reduction = 0.5f;
        REQUIRE(game_target(p, a, target));
        const float tan_x = std::tan(a.vfov * 0.5f) * a.aspect;
        const float edge = 2 * kFrameEdge * 2 * tan_x / (1 + tan_x * tan_x);
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - edge) < 1e-5f);
        CamParams orbit = a;
        orbit.orbit = 3.5f;
        const auto around = game_view(now, orbit, target, 400, 0);
        REQUIRE(std::fabs(around.yaw - edge) < 1e-5f && std::fabs(around.eye[0] + std::sin(around.yaw) * orbit.orbit) < 1e-5f);
        g_settings.latency_reduction = 1;
        REQUIRE(game_target(p, a, target));
        REQUIRE(std::fabs(game_view(now, a, target, 400, 0).yaw - a.max_angle) < 1e-6f);
        g_settings.latency_reduction = 0;
        g_settings.follow_game_camera = true;
    }
    const auto stopped = pose(3, 0.072f, 0.024f);
    REQUIRE(game_target(p, stopped, target));
    REQUIRE(std::fabs(game_view(now + dt, stopped, target, 0, 0).yaw) < 1e-6f);
    REQUIRE(std::fabs(game_view(now, c, target, 0, 0).yaw) < 1e-6f);
    const auto switched = pose(4, 1.0f, 4.0f);
    REQUIRE(!game_view(now + dt, stopped, target, 0, 0).valid);
    REQUIRE(game_view(now + 3 * dt / 4, stopped, target, 0, 0).yaw == 0);
    REQUIRE(game_view(now + dt, stopped, target, 0, 0).yaw == 0);
    const auto after_gap = pose(9, 1.1f, 4.2f);
    REQUIRE(game_view(start + 9 * dt, switched, target, 0, 0).yaw == 0);
    REQUIRE(std::fabs(game_view(start + 10 * dt, after_gap, target, 0, 0).yaw) < 1e-6f);
    CamParams orbit = c;
    orbit.orbit = 3.5f;
    orbit.pitch_per_count = -0.002f;
    for (const int counts : {-300, 300}) {
        const auto fast = limit_game_view(orbit, mouse_view(orbit, counts, 0), true);
        REQUIRE(fast.yaw * counts > 0 && std::fabs(fast.yaw) < 0.024f);
        REQUIRE(std::fabs(fast.eye[0] + std::sin(fast.yaw) * orbit.orbit) < 1e-5f);
        const auto vertical = limit_game_view(orbit, mouse_view(orbit, 0, counts), true);
        REQUIRE(vertical.pitch * counts < 0 && std::fabs(vertical.pitch) < 0.017f);
        REQUIRE(std::fabs(vertical.eye[1] + std::sin(vertical.pitch) * orbit.orbit) < 1e-5f);
    }
    g_settings = Settings{};
    g_show_delay = g_cam_delay = 0;
    std::puts("In-game views OK: gamepad, latch, mouse fallback, frame horizon and edge budget, stop, 2x/6x timing, cuts and orbit limits");
    return 0;
}

// Alternating pans around a stationary target, with a different FG queue age
// on each picture. Test the actual projection at the pivot as well as the turn.
static int check_group_views() {
    using namespace r2w;
    using namespace DirectX;
    const int64_t ms = qpc_freq() / 1000, dt = 40 * ms, start = qpc_now() + 2 * qpc_freq();
    constexpr float radius = 8.81f;
    const float turns[] = {0, 0.20f, 0.51f, 0.51f, 0.36f, 0.05f, -0.10f, 0.03f, 0.14f, 0.14f, 0.14f};
    CamParams shots[11]{};
    GroupRefresh repeat;
    float predicted = 0.0f;
    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.warp_movement_third_person = true;
    for (int i = 0; i < 11; ++i) {
        camera::FrameCam f;
        f.valid = f.has_index = f.orientation_ok = f.position_ok = f.depth_ok = true;
        f.index = 4500 + i;
        f.qpc = start + dt * i;
        f.up_axis = 2;
        f.pitch = -0.168f;
        f.fwd[0] = std::sin(turns[i]) * std::cos(f.pitch);
        f.fwd[1] = std::cos(turns[i]) * std::cos(f.pitch);
        f.fwd[2] = std::sin(f.pitch);
        f.up[2] = std::cos(f.pitch);
        f.right[0] = std::cos(turns[i]);
        f.right[1] = -std::sin(turns[i]);
        f.pos[0] = -1770.8f - radius * f.fwd[0];
        f.pos[1] = -4367.23f - radius * f.fwd[1];
        f.pos[2] = 3.75f - radius * f.fwd[2];
        f.near_dist = 0.05f;
        camera::on_constants(f);
        REQUIRE(camera::find(true, f.index, f) == 2);
        auto& c = shots[i];
        c.base = camera::pose_of(f);
        c.vfov = 51.3f / 57.29578f;
        c.pitch0 = f.pitch;
        c.aspect = 1.6f;
        c.orbit = radius;
        c.near_o = 0.05f;
        c.depth = c.character_mask = true;
        c.ref_qpc = c.base.t;
        if (i == 6) {
            c.grouped = true;
            c.refresh = {dt / 6, true, true};
            c.first_shown = c.base.t + 60 * ms;
            const auto half = presenter_view(c.first_shown + dt / 12, c, &repeat);
            REQUIRE(half.valid && half.yaw < 0 && !half.sampled);
            predicted = half.yaw;
        } else if (i == 7) {
            const auto& previous = shots[6];
            const auto full = presenter_view(previous.first_shown + dt / 6, previous, &repeat);
            REQUIRE(full.valid && std::fabs(full.yaw - 2.0f * predicted) < 1e-5f);
            REQUIRE(presenter_view(previous.first_shown + dt, previous, &repeat).yaw == full.yaw);
            REQUIRE(presenter_view(previous.first_shown + dt, previous).yaw > 0);
        }
    }
    int tested = 0, moving = 0;
    float peak = 0, jump = 0, last = 0;
    for (const int n : {2, 6}) {
        for (int j = 1; j < 10; ++j) {
            g_fg = {};
            g_fg.on = g_fg.prev_ok = true;
            g_fg.prev = shots[j - 1];
            g_fg.cadence.size = n;
            for (int i = 0; i < n; ++i) {
                g_fg.cadence.place = i;
                Prep p{};
                p.by_index = p.cam.has_index = true;
                p.cam_match = p.depth_match = 2;
                p.depth_source = DepthSource::streamline;
                p.generated = g_fg.cadence.generated();
                p.fg_t = g_fg.cadence.fraction();
                CamParams c = shots[j];
                fg_camera(p, c);
                REQUIRE(game_target(p, c, c.refresh) && c.refresh.follow && c.refresh.move);
                c.first_shown = c.base.t + (i % 2 ? 140 : 60) * ms;
                const float step = turns[j + !p.generated] - turns[j - p.generated];
                const auto check = [&](const View& v) {
                    const auto pair = view_cameras(c, v);
                    const auto pt = XMVectorScale(view_forward(c, 0, 0), radius);
                    const auto subject = XMVector3TransformCoord(pt, pair.target * pair.proj);
                    const float x = 1280 * XMVectorGetX(subject), y = 800 * XMVectorGetY(subject);
                    peak = std::max(peak, std::hypot(x, y));
                    jump = std::max(jump, std::fabs(x - last));
                    last = x;
                    ++tested;
                    return v.valid && std::isfinite(x) && std::isfinite(y) && std::fabs(v.yaw) <= 0.025f;
                };
                const View in_game = game_view(c.first_shown, c, c.refresh, i % 2 ? 5000 : -5000, 0);
                REQUIRE(check(in_game));
                if (step != 0) REQUIRE(in_game.yaw * step > 0);
                else REQUIRE(std::fabs(in_game.yaw) < 1e-5f);
                g_settings.latency_reduction = 0;
                float previous = 0;
                GroupRefresh track;
                for (int k = 0; k <= 5; ++k) {
                    const View own = presenter_view(c.first_shown + k * c.refresh.lead / 4, c, &track);
                    REQUIRE(check(own));
                    if (!k) REQUIRE(own.yaw == 0);
                    if (k && k <= 4 && step != 0) {
                        REQUIRE((own.yaw - previous) * step > 0);
                        ++moving;
                    }
                    if (k >= 4) REQUIRE(std::fabs(own.yaw - in_game.yaw) < 1e-5f);
                    previous = own.yaw;
                }
            }
        }
    }
    std::printf("FG orbit: %d views, %d moving refreshes, peak subject offset %.4f px, adjacent %.4f px at 2560x1600\n",
                tested, moving, peak, jump);
    REQUIRE(peak < 0.20f && jump < 0.20f && moving > 100);
    Prep resume{};
    resume.by_index = resume.generated = true;
    resume.present_index = 4505;
    resume.depth_source = DepthSource::streamline;
    resume.depth_match = 2;
    resume.fg_t = 1.0f / 6.0f;
    resume.cam_match = camera::find(true, resume.present_index, resume.cam);
    REQUIRE(resume.cam_match == 2);
    for (int failure = 0; failure <= 4; ++failure) {
        g_fg = {};
        g_fg.on = true;
        g_fg.cadence.size = 6;
        CamParams first = shots[5];
        Prep p = resume;
        if (failure == 1) p.by_index = false;
        if (failure == 2) p.cam.vfov = 1.3f;
        if (failure == 3) p.cam.qpc += 200 * ms;
        if (failure == 4) first.missing_subject_depth = true;
        fg_camera(p, first);
        REQUIRE(game_target(p, first, first.refresh) == (failure == 0));
        if (!failure) {
            REQUIRE(g_fg.recovered == 1 && g_fg.prev.base.t == shots[4].base.t);
            REQUIRE(first.base.t > shots[4].base.t && first.base.t < shots[5].base.t);
        }
    }
    // A queued picture does not borrow the next group's timing or a later
    // sample across a cut. Missing depth cannot turn a protected subject.
    auto held = shots[10];
    held.first_shown = held.base.t + 80 * ms;
    held.grouped = true;
    held.refresh = {dt / 6, true, true};
    REQUIRE(std::fabs(presenter_view(held.first_shown + dt, held).yaw) < 1e-5f);
    auto next = resume.cam;
    next.index = 4511;
    next.qpc = held.base.t + dt;
    next.pos[0] += 100;
    camera::on_constants(next);
    REQUIRE(!presenter_view(held.first_shown + dt, held).valid);
    WarpStatus st{};
    resume.depth_match = 1;
    resume.fg_depth_cached = true;
    resume.orbit = radius;
    REQUIRE(make_cam(resume, st).missing_subject_depth);
    resume.depth_match = 2;
    REQUIRE(!make_cam(resume, st).missing_subject_depth);
    std::puts("FG recovery OK: adjacent token, no marker, zoom, expired pose, depth mismatch, queued cut and mid-refresh reversal");
    g_fg = {};
    g_settings = Settings{};
    return 0;
}

// Keep the size reported by DLSS-G tied to a single, recent game camera,
// even when the next camera has arrived before the group's first present.
static int check_dynamic_groups() {
    using namespace r2w;
    using namespace r2w::camera;
    const int64_t ms = qpc_freq() / 1000;
    const int64_t start = qpc_now() + 8 * qpc_freq();
    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.protect_character = false;
    g_fg = {};
    g_fg.on = true;
    const auto make_frame = [&](uint32_t i) {
        FrameCam f{};
        f.has_index = f.valid = f.depth_ok = f.orientation_ok = f.position_ok = f.clip_ok = true;
        f.index = 6100 + i;
        f.qpc = start + 32 * ms * i;
        f.near_dist = 0.1f;
        f.vfov = 0.7f;
        const float a = 0.014f * i;
        f.fwd[0] = std::sin(a);
        f.fwd[2] = std::cos(a);
        f.up[1] = 1.0f;
        f.right[0] = f.fwd[2];
        f.right[2] = -f.fwd[0];
        f.clip_to_prev[0] = f.clip_to_prev[5] = f.clip_to_prev[10] = f.clip_to_prev[15] = 1;
        f.clip_to_prev[2] = 0.001f * (1 + i);
        return f;
    };
    on_constants(make_frame(0));
    on_constants(make_frame(1));
    int pictures = 0;
    for (uint32_t frame = 1; frame <= 30; ++frame) {
        const auto f = make_frame(frame);
        const int64_t now = f.qpc + 36 * ms;
        on_constants(make_frame(frame + 1));
        const uint32_t size = 2 + frame % 5;
        float matrix[16]{};
        for (int k = 0; k < 16; ++k) matrix[k] = f.clip_to_prev[frame % 2 ? (k % 4) * 4 + k / 4 : k];
        REQUIRE(note_batch(matrix, 1, size - 1, now));
        REQUIRE(batch_size(f.index, now) == size && batch_size(f.index + 1, now) == 0);
        if (frame > 1) {
            g_fg.prev_ok = g_fg.current_ok;
            g_fg.prev = g_fg.current;
            g_fg.current_ok = false;
        }
        for (uint32_t pos = 0; pos < size; ++pos) {
            g_fg.cadence.next(f.index, pos ? 0 : batch_size(f.index, now));
            const auto& cadence = g_fg.cadence;
            REQUIRE(cadence.reported && cadence.size == size && cadence.place == pos);
            Prep p{};
            p.w = 2560;
            p.h = 1600;
            p.by_index = true;
            p.present_index = f.index;
            p.cam_match = find(true, f.index, p.cam);
            p.depth_source = DepthSource::streamline;
            p.depth_match = 2;
            p.generated = cadence.generated();
            p.fg_t = cadence.fraction();
            WarpStatus st{};
            CamParams c = make_cam(p, st);
            fg_camera(p, c);
            REQUIRE(game_target(p, c, c.refresh) && c.refresh.follow && c.refresh.lead == 32 * ms / size);
            c.first_shown = now;
            GroupRefresh step;
            const auto first = presenter_view(now, c, &step);
            const auto second = presenter_view(now + c.refresh.lead, c, &step);
            const auto in_game = game_view(now, c, c.refresh, 0, 0);
            REQUIRE(first.valid && !first.yaw && second.valid && second.yaw > 0);
            REQUIRE(in_game.valid && std::fabs(second.yaw - in_game.yaw) < 1e-5f);
            ++pictures;
        }
    }
    const auto f = make_frame(31);
    const int64_t now = f.qpc + ms;
    REQUIRE(!note_batch(f.clip_to_prev, 0, 5, now) && !note_batch(f.clip_to_prev, 6, 5, now));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 8, now) && !note_batch(f.clip_to_prev, 2, 4, now));
    REQUIRE(!note_batch(nullptr, 1, 2, now));
    auto invalid = f;
    invalid.clip_to_prev[5] = NAN;
    REQUIRE(!note_batch(invalid.clip_to_prev, 1, 2, now));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 2, f.qpc - 1));
    REQUIRE(!note_batch(f.clip_to_prev, 1, 2, now + 101 * ms));
    REQUIRE(!batch_size(f.index, now));
    REQUIRE(note_batch(f.clip_to_prev, 1, 4, now));
    REQUIRE(note_batch(f.clip_to_prev, 2, 4, now));
    REQUIRE(!batch_size(f.index, now + 101 * ms));
    REQUIRE(!note_batch(f.clip_to_prev, 3, 5, now) && !batch_size(f.index, now));
    clear_batches();
    auto same = f;
    ++same.index;
    same.qpc = now;
    on_constants(same);
    REQUIRE(!note_batch(f.clip_to_prev, 1, 5, now));
    REQUIRE(!batch_size(f.index, now) && !batch_size(same.index, now));
    same.clip_ok = false;
    on_constants(same);
    REQUIRE(note_batch(f.clip_to_prev, 1, 2, now) && batch_size(f.index, now) == 3);
    clear_batches();
    REQUIRE(!batch_size(f.index, now));
    g_fg = {};
    std::printf("Dynamic MFG OK: %d pictures in both modes, matrix layouts, lookahead, ambiguity, expiry, reset and conflicts\n", pictures);
    return 0;
}

// Direct DLSS supplies a pose when RR runs, not a Streamline token or an input timestamp.
// Exercise a fixed subject through left/right reversals, including a 93 ms frame.
static int check_direct_views() {
    using namespace r2w;
    using namespace DirectX;
    using namespace camera::input;
    // A right-handed Z-up view, reversed Z, with both matrix layouts and a small roll.
    for (bool transpose : {false, true}) for (bool origin : {false, true}) {
        const XMVECTOR eye = origin ? XMVectorZero() : XMVectorSet(1275.31f, -306.44f, -1.50f, 1);
        const auto fwd = XMVector3Normalize(XMVectorSet(0.01f, 1.0f, -0.3f, 0));
        const auto up = XMVectorSet(0.025f, 0, 1, 0);
        const auto view = XMMatrixLookToRH(eye, fwd, up);
        const float vfov = 0.23911f;
        const auto proj = XMMatrixPerspectiveFovRH(vfov, 1.6f, 10000.0f, 0.15f);
        XMFLOAT4X4 w, p;
        XMStoreFloat4x4(&w, transpose ? XMMatrixTranspose(view) : view);
        XMStoreFloat4x4(&p, transpose ? XMMatrixTranspose(proj) : proj);
        camera::FrameCam f;
        REQUIRE(hooks::decode_camera(&w._11, &p._11, 1, f));
        REQUIRE(f.ngx && f.orientation_ok && f.position_ok && f.depth_ok && f.up_axis == 2);
        REQUIRE(std::fabs(f.vfov - vfov) < 1e-5f && std::fabs(f.aspect - 1.6f) < 1e-5f);
        REQUIRE(std::fabs(f.near_dist - 0.15f) < 1e-5f && std::fabs(f.fwd[1] - XMVectorGetY(fwd)) < 1e-5f);
        REQUIRE(std::fabs(f.pos[0] - XMVectorGetX(eye)) < 0.001f && std::fabs(f.pos[1] - XMVectorGetY(eye)) < 0.001f);
        p._44 = 1;
        REQUIRE(!hooks::decode_camera(&w._11, &p._11, 1, f));
        p._44 = 0;
        w._13 = NAN;
        REQUIRE(!hooks::decode_camera(&w._11, &p._11, 1, f));
    }
    REQUIRE(!stick_active(7849, -7849, 8689, -8689));
    for (int i = 0; i < 180; ++i) REQUIRE(stick_active(0, 0, -19000, 0));
    REQUIRE(!stick_active(0, 0, 0, 0));
    Step steps[12]{};
    const int dx[] = {12, 53, 32, -39, -58, 0, 34, 41, -75, 0, 0, 0};
    for (int i = 0; i < 12; ++i) {
        steps[i].qpc = 40 * (i + 1);
        steps[i].dx = dx[i];
        steps[i].yaw = i < 2 ? 0 : dx[i - 2] * 0.056;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (int i = 0; i < 12; ++i)
        steps[i].yaw = i < 2 ? 0 : (dx[i - 1] + dx[i - 2]) * 0.028;
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = 1.5;  // scripted pan despite mouse reversals
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = 0;
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.dx = 2;
        s.yaw = 0.112;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) s.yaw = -0.112;
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.yaw = 0;
        s.pitch = -0.112;
    }
    REQUIRE(!follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    for (auto& s : steps) {
        s.dx = 0;
        s.dy = 2;
    }
    REQUIRE(follows_sweep(steps, 0, 480, 1000, 0.056, -0.056));
    REQUIRE(!follows_sweep(steps, 0, 1000, 1000, 0.056, -0.056));

    g_settings = Settings{};
    g_settings.use_markers = false;
    g_settings.warp_movement_third_person = true;
    g_settings.latency_reduction = 0;
    g_fg = {};
    g_cam_delay = qpc_freq() / 100;  // wrong for the new picture
    g_mouse_moved = qpc_now();
    const int64_t ms = qpc_freq() / 1000;
    const int64_t start = qpc_now() - ms * 10;
    constexpr float pivot = 3.5f;
    float radius = pivot, near_plane = 0.15f;
    const auto send = [&](int i, int time, float angle, float shift = 0.0f) {
        camera::FrameCam f;
        f.valid = f.orientation_ok = f.position_ok = f.depth_ok = f.ngx = true;
        f.present = 700 + i;
        f.qpc = start + time * ms;
        f.up_axis = 2;
        f.fwd[0] = std::sin(angle);
        f.fwd[1] = std::cos(angle);
        f.right[0] = f.fwd[1];
        f.right[1] = -f.fwd[0];
        f.up[2] = 1.0f;
        f.pos[0] = 1275.31f - radius * f.fwd[0] + shift;
        f.pos[1] = -306.44f - radius * f.fwd[1];
        f.near_dist = near_plane;
        f.vfov = 1.0471976f;
        camera::note_input_activity();
        camera::on_constants(f);
        return f;
    };
    const auto picture = [&](int i) {
        Prep p;
        p.w = 2560;
        p.h = 1600;
        p.frame = 700 + i;
        p.cam_match = camera::find(true, 12345, p.cam, p.frame);
        p.depth_source = DepthSource::dlss;
        p.depth_w = 1280;
        p.depth_h = 800;
        p.orbit = chosen_pivot();
        p.near_o = std::max(near_plane, p.orbit * 0.02f);
        p.far_o = std::max(p.near_o * 4000, p.orbit * 200);
        WarpStatus st;
        CamParams c = make_cam(p, st);
        c.first_shown = c.base.t + (i % 2 ? 83 : 27) * ms;
        return c;
    };
    send(0, 0, 0);
    send(1, 38, 0.12f);
    auto a = picture(0);
    REQUIRE(a.direct && a.base.ok && a.base.t == start && a.orbit == 0);
    camera::FrameCam future;
    REQUIRE(camera::find(false, 0, future, 699) == 0);
    Prep p;
    p.frame = 700;
    REQUIRE(camera::find(false, 0, p.cam, p.frame) == 1 && p.cam.present == p.frame);
    g_depth[0].frame = 700;
    g_depth[0].camera_qpc = p.cam.qpc;
    g_depth[1].frame = 701;
    g_depth[1].camera_qpc = p.cam.qpc + 38 * ms;
    g_depth_latest = 1;
    REQUIRE(depth_copy_for(p) == 0);
    g_fg.on = g_fg.by_index = true;
    g_fg.index = 45;
    g_fg.cadence.size = 6;
    for (int i = 0; i < 6; ++i) {
        Prep generated;
        generated.frame = 700 + i;
        generated.by_index = true;
        generated.present_index = g_fg.index;
        g_fg.cadence.place = i;
        pick_camera(generated);
        REQUIRE(generated.cam.present == 700 && generated.grouped_camera == (i != 0));
        REQUIRE(depth_copy_for(generated) == 0);
    }
    g_fg = {};
    ++p.cam.qpc;
    REQUIRE(depth_copy_for(p) == -1);
    g_depth[0] = g_depth[1] = {};
    g_depth_latest = -1;
    const auto early = presenter_view(a.first_shown + 22 * ms, a);
    REQUIRE(early.valid && early.yaw > 0 && std::fabs(early.eye[0] + pivot * std::sin(early.yaw)) < 0.0002f);
    REQUIRE(!presenter_view(a.first_shown - ms, a).valid);
    REQUIRE(!presenter_view(a.first_shown + 101 * ms, a).valid);
    const auto stale = picture(2);
    REQUIRE(stale.direct && !stale.base.ok && !presenter_view(start, stale).valid);
    REQUIRE(!game_view(start, stale, {}, 2000, 0).valid);

    send(2, 76, -0.04f);
    send(3, 114, 0.04f);
    REQUIRE(std::fabs(chosen_pivot() - pivot) < 0.002f);
    const int times[] = {114, 207, 245, 319, 357, 395, 433, 471};
    const float angles[] = {0.04f, -0.24f, 0.07f, -0.18f, 0.03f, 0.02f, 0.03f, 0.01f};
    float worst = 0.0f, max_step = 0.0f, last_px = 0.0f;
    int samples = 0;
    for (int i = 0; i < 7; ++i) {
        send(4 + i, times[i + 1], angles[i + 1]);
        CamParams c = picture(3 + i);
        REQUIRE(c.base.ok && std::fabs(c.orbit - pivot) < 0.003f);
        for (int refresh = 0; refresh * 1000 < 240 * (times[i + 1] - times[i]); ++refresh) {
            const auto v = presenter_view(c.first_shown + refresh * qpc_freq() / 240, c);
            REQUIRE(v.valid && v.sampled && std::fabs(v.yaw) <= 0.01801f);
            if (!refresh) REQUIRE(std::fabs(v.yaw) < 1e-6f);
            else REQUIRE(v.yaw * (angles[i + 1] - angles[i]) > 0.0f);
            const Cameras cameras = view_cameras(c, v);
            const auto pos = XMVector3TransformCoord(XMVectorSet(0, 0, pivot, 1), cameras.target * cameras.proj);
            const float px = XMVectorGetX(pos) * 1280.0f;
            worst = std::max(worst, std::fabs(px));
            max_step = std::max(max_step, std::fabs(px - last_px));
            last_px = px;
            ++samples;
        }
        CamParams narrow = c;
        narrow.vfov = 0.23911f;
        const auto tiny = presenter_view(narrow.first_shown + 34 * ms, narrow);
        REQUIRE(tiny.valid && std::fabs(tiny.yaw) < 0.007f);
        narrow.depth = false;
        narrow.orbit = 0;
        const auto fallback = presenter_view(narrow.first_shown + 34 * ms, narrow);
        REQUIRE(fallback.valid && std::fabs(fallback.yaw) < 0.001f && fallback.eye[0] == 0.0f);
    }
    REQUIRE(worst < 0.25f && max_step < 0.25f);
    // Check the mapping used by edge_smear itself. A small centre error can still leave
    // a large reflected strip at a corner when turning diagonally at a steep pitch.
    float max_border = 0.0f, max_flat_border = 0.0f;
    for (bool depth : {true, false}) for (float vfov : {0.23911f, 0.65f, 1.0471976f, 1.5f})
    for (float pitch : {-0.8f, -0.2f, 0.0f, 0.65f}) for (float yaw : {-0.35f, 0.35f})
    for (float tilt : {-0.25f, 0.0f, 0.25f}) {
        CamParams c = a;
        c.depth = depth;
        c.orbit = depth ? pivot : 0.0f;
        c.pitch0 = pitch;
        c.vfov = vfov;
        View raw;
        raw.valid = true;
        raw.yaw = yaw;
        raw.pitch = tilt;
        add_orbit(c, 0, 0, yaw, tilt, raw.eye);
        const View v = limit_game_view(c, raw, false);
        REQUIRE(v.valid && v.yaw * yaw > 0);
        if (depth) {
            const auto k = view_cameras(c, v);
            const auto subject = XMVectorScale(view_forward(c, 0, 0), pivot);
            const auto px = XMVector3TransformCoord(subject, k.target * k.proj);
            REQUIRE(std::fabs(XMVectorGetX(px)) * 1280 < 0.1f && std::fabs(XMVectorGetY(px)) * 800 < 0.1f);
        }
        float m[32];
        build_matrix(m, c, v);
        REQUIRE(finite_matrix(m));
        XMFLOAT4X4 to_drawn;
        std::memcpy(&to_drawn, m, sizeof(to_drawn));
        for (float x : {-1.0f, 1.0f}) for (float y : {-1.0f, 1.0f}) {
            const auto mapped = XMVector3TransformCoord(XMVectorSet(x, y, 0.99999f, 1), XMLoadFloat4x4(&to_drawn));
            const float edge = (std::max(std::fabs(XMVectorGetX(mapped)), std::fabs(XMVectorGetY(mapped))) - 1.0f) * 0.5f;
            REQUIRE(std::isfinite(edge));
            float& peak = depth ? max_border : max_flat_border;
            peak = std::max(peak, edge);
        }
    }
    std::printf("Direct DLSS corners: worst outside original picture %.3f%% with depth, %.3f%% without depth\n",
                max_border * 100, max_flat_border * 100);
    REQUIRE(max_border < 0.045f && max_flat_border < 0.006f);
    const auto last = picture(10);
    REQUIRE(presenter_view(last.first_shown + ms * 8, last).yaw < 0);
    REQUIRE(presenter_view(last.first_shown + ms * 16, last).yaw == presenter_view(last.first_shown + ms * 55, last).yaw);
    camera::Motion m;
    REQUIRE(camera::motion_at(last.base.t + 12 * ms, last.base, false, m, {false, pivot}));
    REQUIRE(m.move[0] == 0.0f && std::fabs(m.yaw) < 1e-6f);
    send(11, 509, 0.01f, 0.1f);
    REQUIRE(presenter_view(last.first_shown + ms * 22, last).eye[0] > 0.01f);
    CamParams flat = last;
    flat.depth = false;
    flat.orbit = 0;
    REQUIRE(presenter_view(flat.first_shown + ms * 22, flat).eye[0] == 0);
    const auto before_cut = picture(11);
    send(12, 547, 1.25f);
    REQUIRE(!presenter_view(before_cut.first_shown + ms * 20, before_cut).valid);
    REQUIRE(chosen_pivot() == 0);
    auto changed = send(13, 585, 1.28f);
    const auto before_zoom = picture(13);
    REQUIRE(presenter_view(before_zoom.first_shown + ms * 10, before_zoom).yaw > 0);
    changed.vfov = 0.23911f;
    changed.qpc += ms * 38;
    ++changed.present;
    camera::on_constants(changed);
    REQUIRE(!presenter_view(before_zoom.first_shown + ms * 10, before_zoom).valid);
    const auto after_zoom = picture(14);
    REQUIRE(after_zoom.base.ok && presenter_view(after_zoom.first_shown + ms * 10, after_zoom).yaw == 0);
    send(15, 650, 0.4f);
    send(16, 677, 0.42f);
    REQUIRE(!chosen_pivot());
    const auto before_switch = picture(16);
    send(17, 704, 0);
    REQUIRE(!camera_ignores_mouse() && !presenter_view(before_switch.first_shown + 10 * ms, before_switch).valid);
    for (int i = 1; i <= 4; ++i) send(17 + i, 704 + 27 * i, i * 0.04f);
    REQUIRE(std::fabs(chosen_pivot() - pivot) < 0.003f);
    const auto sweep = [&](int id, bool sampled) {
        auto c = picture(id);
        c.vfov = 51.3f * XM_PI / 180.0f;
        const float f = 800.0f / std::tan(c.vfov * 0.5f);
        float last = 0.0f;
        int advanced = 0;
        DirectTurns turns;
        for (int i = 0; i <= 6; ++i) {
            const View v = presenter_view(c.first_shown + i * qpc_freq() / 240, c);
            REQUIRE(v.valid && (!i || v.sampled == sampled));
            turns.record(v, !i, f);
            const auto k = view_cameras(c, v);
            const auto subject = XMVector3TransformCoord(XMVectorSet(0, 0, pivot, 1), k.target * k.proj);
            REQUIRE(std::fabs(XMVectorGetX(subject)) * 1280 < 0.1f);
            const float px = f * std::tan(v.yaw);
            if (i && px > last + 0.25f) ++advanced;
            last = px;
        }
        REQUIRE(turns.count == 7 && turns.extra == 6 && turns.changed == advanced && turns.peak > 0.8f);
        turns.record(turns.last, false, f);
        turns.record(View{0, 0, {}, true, true}, true, f);
        turns.record({}, false, f);
        REQUIRE(turns.extra == 8 && turns.changed == advanced && turns.missing == 1);
        std::printf("Direct DLSS turn (%s): %d/6 moving refreshes, %.2f px far motion\n",
                    sampled ? "measured" : "predicted", advanced, last);
        return advanced;
    };
    const int predicted = sweep(21, false);
    send(22, 839, 0.20f);
    const int measured = sweep(21, true);
    REQUIRE(predicted == 6 && measured == 6);
    // A near clip plane can be far closer to the eye than the orbit radius.
    // Keep the turn visible and the stationary subject centred even with sparse mouse reports.
    for (int run = 0; run < 2; ++run) {
        const int id = 30 + run * 10, t = 1500 + run * 1000;
        near_plane = run ? 0.15f : 0.02f;
        radius = run ? 26.0f : pivot;
        for (int i = 0; i <= 6; ++i) send(id + i, t + i * 27, i * 0.04f);
        CamParams c = picture(id + 6);
        c.vfov = 51.3f * XM_PI / 180;
        const float focal = 800.0f / std::tan(c.vfov * 0.5f);
        const auto own = presenter_view(c.first_shown + ms * 25, c);
        GameTarget target;
        target.follow = target.move = true;
        int64_t x, y;
        g_input.read(x, y);
        c.ref_x = x;
        c.ref_y = y;
        c.yaw_per_count = 0.0014f;
        camera::record_mouse(c.base.t, x + 60, y);
        const auto quiet = game_view(c.base.t + 14 * ms, c, target, x, y);
        const auto burst = game_view(c.base.t + 14 * ms, c, target, x - 60, y);
        std::printf("Direct near %.3f radius %.2f: pivot %.3f, own %.3f deg (%.2f px), in-game %.2f/%.2f px\n",
                    near_plane, radius, c.orbit, own.yaw * 57.29578f, own.yaw * focal, quiet.yaw * focal, burst.yaw * focal);
        REQUIRE(own.valid && own.yaw * focal > 20 && std::fabs(c.orbit - radius) < 0.005f);
        REQUIRE(quiet.valid && burst.valid && quiet.yaw * focal > 10 && std::fabs(quiet.yaw - burst.yaw) * focal < 1);
        auto project_subject = [&](const CamParams& camera, const View& view) {
            const auto k = view_cameras(camera, view);
            return XMVectorGetX(XMVector3TransformCoord(XMVectorSet(0, 0, radius, 1), k.target * k.proj)) * 1280;
        };
        REQUIRE(std::fabs(project_subject(c, own)) < 0.2f && std::fabs(project_subject(c, burst)) < 0.2f);
        // A translation far outside the budget must not shrink the angular correction.
        View displaced = own;
        displaced.eye[0] += radius;
        const View limited = limit_game_view(c, displaced, false);
        REQUIRE(limited.valid && std::fabs(limited.yaw - own.yaw) * focal < 0.1f);
        REQUIRE(std::fabs(limited.eye[0] - own.eye[0]) < 0.02f * radius);
        // The next camera arrives while this list is waiting, then the player
        // reverses. A late update may refine the current interval only.
        send(id + 7, t + 189, 0.25f);
        const auto late = game_view(c.base.t + 30 * ms, c, target, x, y);
        REQUIRE(late.valid && std::fabs(late.yaw - 0.01f * 16 / 27) * focal < 0.1f);
        send(id + 8, t + 216, 0.21f);
        const auto queued = game_view(c.base.t + 60 * ms, c, target, x - 600, y);
        REQUIRE(queued.valid && std::fabs(queued.yaw - late.yaw) * focal < 0.1f);
        REQUIRE(!game_view(c.base.t + 101 * ms, c, target, x, y).valid);
        send(id + 9, t + 243, 0.21f);
        const auto stopped = picture(id + 9);
        camera::record_mouse(stopped.base.t, x + 100, y);
        const auto idle = game_view(stopped.base.t + 15 * ms, stopped, target, x - 200, y);
        REQUIRE(idle.valid && std::fabs(idle.yaw) * focal < 0.1f);
        send(id + 10, t + 270, -0.9f);
        REQUIRE(!game_view(stopped.base.t + 32 * ms, stopped, target, x, y).valid);
    }
    // One matching evaluation after a missing one must not restart prediction
    // by itself. The same spacing is normal for a confirmed pair of FG groups.
    send(60, 3500, 0);
    send(62, 3554, 0.35f);
    auto older = picture(60), newer = picture(62);
    REQUIRE(!presenter_view(older.first_shown + 20 * ms, older).valid);
    REQUIRE(std::fabs(presenter_view(newer.first_shown + 12 * ms, newer).yaw) < 1e-6f);
    REQUIRE(camera::motion_at(newer.base.t + 12 * ms, newer.base, true, m, {false, 0, true}));
    REQUIRE(m.local_orbit == 0.0f && m.predicted_yaw == 0.0f);
    older.base.present_step = newer.base.present_step = 2;
    REQUIRE(camera::motion_at(newer.base.t + 12 * ms, newer.base, true, m, {false, 0, true}));
    REQUIRE(std::fabs(m.local_orbit - radius) < 0.005f && m.predicted_yaw > 0.0f);
    older.orbit = newer.orbit = radius;
    REQUIRE(!camera::continuous(older.base, newer.base));
    REQUIRE(camera::continuous(older.base, newer.base, radius));
    const auto midpoint = lerp_cam(older, newer, 0.5f);
    REQUIRE(std::fabs(midpoint.base.pos[0] + radius * midpoint.base.fwd[0] - 1275.31f) < 0.0002f);
    REQUIRE(std::fabs(midpoint.base.pos[1] + radius * midpoint.base.fwd[1] + 306.44f) < 0.0002f);
    const auto between = presenter_view(older.first_shown + 20 * ms, older);
    REQUIRE(between.valid && between.sampled && between.yaw > 0.005f);
    auto jumped = newer.base;
    jumped.pos[0] += 4 * radius;
    REQUIRE(!camera::continuous(older.base, jumped, radius));
    // The view can supply good angles but inconsistent translation. Start with
    // no fitted camera pivot, including a side-on foreground and a sloping floor.
    float probes[kProbeRows * kProbeColumns]{};
    for (int r = 0; r < kProbeRows; ++r)
        std::fill_n(probes + r * kProbeColumns, kProbeColumns, 19.0f - r);
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f, 12.0f));
    for (int r = 0; r < kProbeRows; ++r) probes[kProbeColumns * r + 2] = 2.0f;
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    constexpr int shoulder = kProbeColumns / 2 - 1;
    for (int r = 1; r < 3; ++r) probes[kProbeColumns * r + shoulder] = 8.0f;
    REQUIRE(!subject_distance(probes, 0.05f, 200.0f));
    REQUIRE(subject_distance(probes, 0.05f, 200.0f, 8.1f) == 8.1f);
    for (int r = 3; r < 6; ++r) probes[kProbeColumns * r + shoulder] = 8.0f;
    probes[shoulder + 3 * kProbeColumns] = NAN;
    const float inferred = subject_distance(probes, 0.05f, 200.0f);
    REQUIRE(inferred == 8.0f);
    DepthPivot estimate;
    camera::FrameCam stamped;
    stamped.shot = 1;
    stamped.qpc = 9 * ms;
    estimate.observe(1, ms, inferred);
    REQUIRE(!estimate.get(stamped));
    estimate.observe(1, 2 * ms, inferred);
    estimate.observe(1, 3 * ms, 0);
    REQUIRE(estimate.get(stamped) == inferred);
    estimate.observe(1, 4 * ms, inferred * 1.1f);
    REQUIRE(std::fabs(estimate.get(stamped) - inferred) <= 0.016f * inferred);
    // A pan can hide the centre sample for several frames. Keep this shot's
    // distance while the capture is in flight, but not across a cut or a long absence.
    const float prior = estimate.get(stamped);
    for (int i = 1; i <= 5; ++i) {
        estimate.observe(1, (4 + i * 32) * ms, 0);
        stamped.qpc = (4 + (i + 4) * 32) * ms;
        REQUIRE(estimate.get(stamped) == prior);
    }
    auto another_shot = stamped;
    another_shot.shot = 2;
    REQUIRE(!estimate.get(another_shot));
    estimate.observe(1, 196 * ms, inferred);
    REQUIRE(estimate.get(stamped) > 0);
    estimate.observe(2, 160 * ms, 0);  // an older result may never invalidate a newer shot
    REQUIRE(estimate.get(stamped) > 0);
    const auto saved_pivot = g_frame.depth_pivot;
    const auto saved_stats = g_frame.protection;
    g_frame.depth_pivot = estimate;
    g_frame.protection = {};
    Prep partial;
    partial.cam = stamped;
    partial.cam.ngx = true;
    partial.cam_match = 1;
    partial.w = 2560;
    partial.h = 1600;
    WarpStatus status;
    const auto follow_subject = [&](bool visible, bool depth) {
        partial.character_mask = partial.depth_pivot = visible;
        partial.depth_source = depth ? DepthSource::dlss : DepthSource::none;
        partial.orbit = visible ? inferred : 0;
        return make_cam(partial, status);
    };
    const View pan{0.05f, 0.01f, {0.1f, 0, 0}, true};
    REQUIRE(follow_subject(true, true).character_mask);
    const auto missing = follow_subject(false, false);
    REQUIRE(missing.missing_subject_depth);
    const auto held = limit_game_view(missing, pan, false);
    REQUIRE(held.valid && !held.yaw && !held.pitch && !held.eye[0]);
    REQUIRE(!follow_subject(false, true).missing_subject_depth);
    const auto resumed = follow_subject(true, true);
    REQUIRE(resumed.character_mask && !resumed.missing_subject_depth && limit_game_view(resumed, pan, false).yaw > 0);
    const auto& stats = g_frame.protection;
    REQUIRE(stats.masked == 2 && stats.drops == 1 && stats.longest == 2 && stats.no_depth == 1);
    partial.cam.shot = 2;
    REQUIRE(!follow_subject(false, false).missing_subject_depth && stats.drops == 1);
    g_frame.depth_pivot = saved_pivot;
    g_frame.protection = saved_stats;
    for (int i = 1; i <= 10; ++i) estimate.observe(1, (196 + i * 32) * ms, 0);
    stamped.qpc = 644 * ms;
    REQUIRE(!estimate.get(stamped));
    std::puts("Foreground continuity OK: off-centre, partial support, five missed probes, lost depth, recovery, timeout and cut");
    near_plane = 0.05f;
    radius = -inferred;  // incompatible with the measured turn
    for (int i = 0; i < 4; ++i) send(80 + i, 5000 + i * 32, 0.068f * i);
    auto tracked = picture(83);
    REQUIRE(!tracked.orbit);
    tracked.orbit = inferred;
    tracked.vfov = 51.3f / 57.29578f;
    tracked.depth_pivot = tracked.character_mask = true;
    const float focal = 800.0f / std::tan(0.5f * tracked.vfov);
    float previous_px = 0, peak_drift = 0;
    for (int i = 0; i <= 8; ++i) {
        const View v = presenter_view(tracked.first_shown + 4 * ms * i, tracked);
        REQUIRE(v.valid);
        const float dx = v.yaw * focal;
        if (i) REQUIRE(dx - previous_px > 12 && dx - previous_px < 16);
        previous_px = dx;
        const auto pair = view_cameras(tracked, v);
        const auto subject = XMVector3TransformCoord(XMVectorSet(0, 0, inferred, 1), pair.target * pair.proj);
        peak_drift = std::max(peak_drift, std::fabs(XMVectorGetX(subject)) * 1280);
    }
    REQUIRE(peak_drift < 0.1f && previous_px > 110);
    auto unprotected = tracked;
    unprotected.character_mask = unprotected.depth_pivot = false;
    const auto limited_pan = presenter_view(tracked.first_shown + 32 * ms, unprotected);
    REQUIRE(limited_pan.valid && limited_pan.yaw * focal < 30);
    std::printf("Direct pan, 32 ms: %.1f px protected vs %.1f px limited, subject drift %.4f px\n",
                previous_px, limited_pan.yaw * focal, peak_drift);
    send(84, 5128, 0.136f);
    const auto at_next = presenter_view(tracked.first_shown + 32 * ms, tracked);
    const auto still_queued = presenter_view(tracked.first_shown + 38 * ms, tracked);
    REQUIRE(at_next.valid && at_next.yaw < -0.06f && still_queued.yaw == at_next.yaw);
    REQUIRE(!presenter_view(tracked.first_shown + 105 * ms, tracked).valid);
    auto reversed = picture(84);
    reversed.orbit = inferred;
    reversed.depth_pivot = reversed.character_mask = true;
    const auto turn_back = presenter_view(reversed.first_shown + 25 * ms, reversed);
    REQUIRE(turn_back.valid && turn_back.yaw < 0 && std::fabs(turn_back.yaw) < 0.018f);
    send(85, 5160, 0.346f);
    REQUIRE(presenter_view(reversed.first_shown + 10 * ms, reversed).valid);
    auto before_jump = picture(85);
    before_jump.orbit = inferred;
    before_jump.depth_pivot = before_jump.character_mask = true;
    send(86, 5192, 0.356f, 100.0f);
    REQUIRE(!presenter_view(before_jump.first_shown + 10 * ms, before_jump).valid);
    DirectTurns tiny_changes;
    tiny_changes.record(View{0, 0, {}, true}, true, 1600);
    tiny_changes.record(View{0.0001f, 0, {}, true}, false, 1600);
    REQUIRE(tiny_changes.changed == 0 && tiny_changes.active == 0 && tiny_changes.peak_px < 0.25f);
    tiny_changes.record(View{0.0004f, 0, {}, true}, false, 1600);
    REQUIRE(tiny_changes.changed == 1 && tiny_changes.active == 1 && tiny_changes.peak_px > 0.60f);
    g_pub.seq = 42;
    hide_overlay("menu");
    const uint64_t seqs[] = {40, 41, 42, 43};
    bool ready[] = {true, true, true, false};
    REQUIRE(fg::next_picture(seqs, ready, 4, g_pub.discard_through, true) == -1);
    ready[3] = true;
    REQUIRE(fg::next_picture(seqs, ready, 4, g_pub.discard_through, true) == 3);
    g_settings = Settings{};
    g_mouse_moved = g_cam_delay = 0;
    std::printf("Direct DLSS OK: %d refreshes, peak fixed-pivot error %.4f px, adjacent %.4f px at 2560x1600, input, timing, depth, cuts\n",
                samples, worst, max_step);
    return 0;
}

static int check_clean_route() {
    using namespace r2w;
    using namespace DirectX;
    g_settings = Settings{};
    constexpr float deg = 3.14159265f / 180.0f;
    CamParams c;
    c.vfov = 50.0f * deg;
    c.pitch0 = 0.3f;
    View v;
    v.yaw = 1.5f * deg;
    FixedView fixed;
    const auto route = [&](bool last = false) { return clean_route(c, v, 2160, last, fixed); };
    REQUIRE(route() == WarpRoute::clean);
    v.pitch = 1.5f * deg;
    REQUIRE(route() == WarpRoute::turn);  // combined yaw and pitch
    v.pitch = 0;
    v.yaw = kCleanTurn;
    REQUIRE(route() == WarpRoute::turn);
    v.yaw = -1.89f * deg;
    REQUIRE(route() == WarpRoute::clean);
    c.extra_yaw = -0.1f * deg;
    REQUIRE(route() == WarpRoute::turn);
    c.extra_yaw = 0;

    // Orbits really do move the eye relative to nearer scenery, even with a protected character.
    c.orbit = 3.5f;
    v = {};
    v.yaw = 0.9f * deg;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    REQUIRE(route() == WarpRoute::no_mask);
    c.character_mask = true;
    REQUIRE(route() == WarpRoute::moving);
    v = {};
    v.yaw = 0.01f * deg;
    v.pitch = -0.005f * deg;
    add_orbit(c, 0, 0, v.yaw, v.pitch, v.eye);
    REQUIRE(route() == WarpRoute::clean);
    float buffer[32];
    build_matrix(buffer, c, v);
    REQUIRE(std::memcmp(fixed.matrix, buffer, sizeof(buffer)) == 0);
    const auto load = [&](int i) { return XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(fixed.cameras + 16 * i)); };
    XMFLOAT4X4 m;
    XMStoreFloat4x4(&m, XMMatrixInverse(nullptr, load(0) * load(1)) * (load(2) * load(3)));
    for (int i = 0; i < 16; ++i) REQUIRE(std::fabs(m.m[i / 4][i % 4] - buffer[i]) <= 1e-4f * (1.0f + std::fabs(buffer[i])));
    c.extra_yaw = 0.5f * deg;
    REQUIRE(route() == WarpRoute::moving);
    c = {};
    v = {};
    const float unit = 2.0f * std::tan(c.vfov * 0.5f) * g_settings.near_exclude / 2160.0f;
    v.eye[0] = unit * 1.49f;
    REQUIRE(route() == WarpRoute::clean);
    c.orbit = 0.001f;  // small positive first-person pivot estimate
    REQUIRE(route() == WarpRoute::clean);
    c.orbit = kThirdPersonPivot;
    REQUIRE(route() == WarpRoute::no_mask);
    c.orbit = 0.0f;
    v.eye[0] = -unit * 1.75f;
    REQUIRE(route() == WarpRoute::moving && route(true) == WarpRoute::clean);
    v.eye[0] = unit * 2.01f;
    REQUIRE(route(true) == WarpRoute::moving);
    v.eye[0] = NAN;
    REQUIRE(route() == WarpRoute::invalid);
    v = {};
    c.aspect = 0;
    REQUIRE(route() == WarpRoute::invalid);
    c.aspect = INFINITY;
    REQUIRE(route() == WarpRoute::invalid);
    c = {};
    c.vfov = NAN;
    REQUIRE(route() == WarpRoute::invalid);
    write_matrix_view(buffer, c, v);
    for (int i = 0; i < 32; ++i) REQUIRE(buffer[i] == ((i % 16) % 5 == 0 ? 1.0f : 0.0f));

    c = {};
    GameTarget t;
    c.ref_qpc = 1000;
    REQUIRE(!game_aim_elapsed(c, t, 5000));
    t.lead = 100;
    REQUIRE(game_aim_elapsed(c, t, 1100) && !game_aim_elapsed(c, t, 1099));
    t.follow = c.base.ok = true;
    c.base.t = 2000;
    REQUIRE(!game_aim_elapsed(c, t, 2099) && game_aim_elapsed(c, t, 2100));
    int samples = 0;
    const int64_t now = qpc_now();
    const int64_t ms = qpc_freq() / 1000;
    REQUIRE(!presenter_aim_stable(now, now) && !presenter_aim_stable(now - ms, now));
    g_pres_gpu_wait_hi = 2.5f;
    REQUIRE(presenter_aim_stable(now + 3 * ms, now) && !presenter_aim_stable(now + 2 * ms, now));
    g_settings.latency_reduction = 1.0f;
    REQUIRE(!presenter_aim_stable(now + 3 * ms, now));
    g_pres_gpu_wait_hi = 0.0f;
    g_settings.latency_reduction = 0.0f;
    const auto select = [&](bool eligible) {
        return select_route(c, 2160, 0, now, eligible, [&] { ++samples; return v; });
    };
    v.valid = true;
    REQUIRE(select(false) == WarpRoute::live && samples == 0);
    REQUIRE(select(true) == WarpRoute::live && samples == 1);
    v.sampled = true;
    REQUIRE(select(true) == WarpRoute::clean && samples == 2);
    c.direct = c.depth = true;
    REQUIRE(select(true) == WarpRoute::stable_depth && samples == 2);
    c.direct = false;
    c.grouped = true;
    c.orbit = 8.8f;
    REQUIRE(select(true) == WarpRoute::stable_depth && samples == 2);
    g_settings.clean_warp = 2;
    v.sampled = false;
    REQUIRE(select(false) == WarpRoute::clean && samples == 3);
    v.valid = false;
    REQUIRE(select(true) == WarpRoute::invalid && samples == 4);
    g_lw.fixed_failed = true;
    REQUIRE(select(true) == WarpRoute::unsupported && samples == 4);
    g_settings.clean_warp = 0;
    REQUIRE(select(true) == WarpRoute::off && samples == 4);
    release_latewarp(false);
    REQUIRE(!g_lw.fixed_failed);
    g_settings = Settings{};

    RouteHistory history;
    REQUIRE(!history.begin(1, 0, now));
    history.submitted(WarpRoute::clean, 0, now);
    REQUIRE(history.begin(1, 1, now + 1));
    REQUIRE(!history.begin(2, 1, now + 2));  // setting changed
    history.submitted(WarpRoute::clean, 1, now + 2);
    REQUIRE(!history.begin(2, 3, now + 3));  // skipped a frame
    history.submitted(WarpRoute::clean, 3, now + 3);
    REQUIRE(!history.begin(2, 4, now + qpc_freq()));  // long pause
    for (int i = 0; i <= 100; ++i) {
        const int64_t tick = now + qpc_freq() + i * qpc_freq() / 100;
        history.begin(2, 4 + i, tick);
        history.submitted(i % 2 ? WarpRoute::moving : WarpRoute::clean, 4 + i, tick);
    }
    REQUIRE(std::fabs(g_route_share[0].load() - 51.0f / 101.0f) < 1e-6f);
    reset_routes();
    REQUIRE(g_route_share[0] < 0);

    struct Params {
        void* values[5] = {};
        void Set(const char* name, void* p) {
            const char* keys[] = {"Latewarp.MatrixBuffer", "Latewarp.WorldToViewMatrix", "Latewarp.ViewToClipMatrix",
                                  "Latewarp.PrevRenderedWorldToViewMatrix", "Latewarp.PrevRenderedViewToClipMatrix"};
            for (int i = 0; i < 5; ++i)
                if (!std::strcmp(name, keys[i])) values[i] = p;
        }
    } params;
    auto* resource = reinterpret_cast<ID3D12Resource*>(&params);
    for (int i = 0; i < 12; ++i) {
        const bool use_fixed = (i % 3) == 0;
        bind_camera(&params, resource, use_fixed ? fixed.cameras : nullptr);
        REQUIRE(params.values[0] == (use_fixed ? nullptr : resource));
        for (int j = 0; j < 4; ++j) REQUIRE(params.values[j + 1] == (use_fixed ? fixed.cameras + 16 * j : nullptr));
    }
    std::puts("Clean warp OK: rotation, orbit, parallax, invalid poses, history, fallback and camera binding");
    return 0;
}

// Exercise the final blit. Red marks the uncovered border, green the valid scene, blue the HUD and
// magenta the protected foreground. Neither protected colour may appear in reflected scenery.
static int check_edges(ID3D12CommandQueue* queue) {
    using namespace r2w;
    using namespace DirectX;
    constexpr UINT w = 128, h = 64, pixels = w * h, stride = pixels * 4;
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto src = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto rt = D3D12_RESOURCE_STATE_RENDER_TARGET;
    constexpr auto srv = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    REQUIRE(ensure_blit_pso(format));
    auto image = make_texture(w, h, format, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, rt, L"Edge test output");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Edge test upload");
    auto readback = make_buffer(stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Edge test readback");
    REQUIRE(image && upload && readback);
    ComPtr<ID3D12Resource> textures[3];
    for (UINT i = 0; i < 3; ++i) {
        textures[i] = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Edge test input");
        REQUIRE(textures[i]);
        write_srv(kBlitSrv + i, textures[i].Get(), format);
    }
    const auto rtv = rtv_at(0);
    g_dev.dev->CreateRenderTargetView(image.Get(), nullptr, rtv);
    Slot& slot = g_dev.slots[0];
    CamParams cam;
    cam.aspect = float(w) / h;
    constexpr uint32_t red = 0xff0000ff, green = 0xff00ff00, blue = 0xffff0000, magenta = 0xffff00ff;
    const auto original = [=](UINT i, bool hole) {
        const UINT x = i % w, y = i / w;
        if ((x == 2 || x == w - 3 || x == 11) && y % 4 == 1) return blue;
        if ((y == 2 || y == h - 3 || y == 9) && x % 4 == 2) return magenta;
        return hole ? red : green;
    };
    unsigned tested = 0;
    for (const auto& turn : {View{}, View{0.01f, 0}, View{0.09f, 0}, View{-0.09f, 0}, View{0, 0.1f}, View{0, -0.1f},
                             View{-0.09f, 0.1f}, View{0.09f, -0.1f}, View{0.28f, 0.15f}, View{-0.33f, -0.22f}}) {
        const Cameras k = view_cameras(cam, turn);
        const XMMATRIX m = XMMatrixInverse(nullptr, k.target * k.proj) * (k.rendered * k.proj);
        write_matrix_view(slot.matrix_ptr, cam, turn);
        uint32_t expected[pixels];
        void* mapped = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
        auto* data = static_cast<uint32_t*>(mapped);
        for (UINT i = 0; i < pixels; ++i) {
            const float x = (float(i % w) + 0.5f) * 2 / w - 1, y = 1 - (float(i / w) + 0.5f) * 2 / h;
            XMFLOAT4 v;
            XMStoreFloat4(&v, XMVector4Transform(XMVectorSet(x, y, 0.99999f, 1), m));
            const bool hole = std::max(std::fabs(v.x), std::fabs(v.y)) > v.w;
            data[i] = expected[i] = original(i, hole);
            data[i + pixels] = data[i] == blue ? 0x80000000 : 0;
            data[i + 2 * pixels] = data[i] == magenta ? 255 : 0;
        }
        upload->Unmap(0, nullptr);
        for (float strength : {0.0f, 1.0f, 2.0f}) {
            g_settings.edge_blur = strength;
            REQUIRE(SUCCEEDED(slot.allocator->Reset()) && SUCCEEDED(slot.list->Reset(slot.allocator.Get(), nullptr)));
            auto* list = slot.list.Get();
            D3D12_TEXTURE_COPY_LOCATION tex{}, buf{};
            tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            buf.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            buf.PlacedFootprint.Footprint = {format, w, h, 1, w * 4};
            buf.pResource = upload.Get();
            for (UINT i = 0; i < 3; ++i) {
                tex.pResource = textures[i].Get();
                buf.PlacedFootprint.Offset = i * stride;
                list->CopyTextureRegion(&tex, 0, 0, 0, &buf, nullptr);
                barrier(list, tex.pResource, dest, srv);
            }
            ID3D12DescriptorHeap* heaps[] = {g_dev.heap.Get()};
            list->SetDescriptorHeaps(1, heaps);
            list->SetGraphicsRootSignature(g_dev.gfx_rs.Get());
            list->SetPipelineState(g_dev.pso_blit.Get());
            list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
            const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sc);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            set_blit_params(list, 0, 0, w, h, slot.matrix.Get(), gpu_at(kBlitSrv));
            list->DrawInstanced(3, 1, 0, 0);
            for (auto& t : textures) barrier(list, t.Get(), srv, dest);
            barrier(list, image.Get(), rt, src);
            tex.pResource = image.Get();
            buf.pResource = readback.Get();
            buf.PlacedFootprint.Offset = 0;
            list->CopyTextureRegion(&buf, 0, 0, 0, &tex, nullptr);
            barrier(list, image.Get(), src, rt);
            REQUIRE(SUCCEEDED(list->Close()));
            ID3D12CommandList* lists[] = {slot.exec};
            queue->ExecuteCommandLists(1, lists);
            slot.fence_value = ++g_dev.fence_next;
            REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), slot.fence_value)));
            wait_idle();
            REQUIRE(g_dev.fence->GetCompletedValue() == slot.fence_value);
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &mapped)));
            const auto* got = static_cast<const uint32_t*>(mapped);
            unsigned holes = 0, left = 0, changed = 0;
            for (UINT i = 0; i < pixels; ++i) {
                if (expected[i] == red && strength > 0) {
                    ++holes;
                    if (got[i] != green && left < 12) std::printf("unfilled %u,%u got %08x\n", i % w, i / w, got[i]);
                    left += got[i] != green;
                } else {
                    changed += got[i] != expected[i];
                }
            }
            readback->Unmap(0, nullptr);
            if (left || changed) std::printf("Edge test (%g,%g) strength %g, %u/%u unfilled, %u changed\n",
                                             turn.yaw, turn.pitch, strength, left, holes, changed);
            REQUIRE(!changed && !left);
            tested += holes;
        }
    }
    REQUIRE(tested > 1000);
    g_settings.edge_blur = 1.0f;
    std::printf("Mirrored edges OK: %u pixels, yaw, pitch, corners, HUD, character, disabled and static\n", tested);
    return 0;
}

// Functions for the far hook check, in a code section of their own (the rest of its page stays unused).
// push rbp; push rbx; push rsi; push rdi; lea rax, [rcx + rdx]; pop rdi; pop rsi; pop rbx; pop rbp; ret
#pragma section(".r2wfar", read, execute)
__declspec(allocate(".r2wfar")) static const unsigned char kAdd[] = {0x40, 0x55, 0x53, 0x56, 0x57, 0x48, 0x8D, 0x04, 0x11,
                                                                    0x5F, 0x5E, 0x5B, 0x5D, 0xC3};
// mov rax, [rip]; ret: an instruction that reads relative to where it is cannot be moved.
__declspec(allocate(".r2wfar")) static const unsigned char kRelative[] = {0x48, 0x8B, 0x05, 0x00, 0x00, 0x00, 0x00, 0xC3};

using AddFn = int64_t (*)(int64_t, int64_t);
static void* g_add_next = nullptr;
static int g_add_calls = 0;
static int64_t add_detour(int64_t a, int64_t b) {
    ++g_add_calls;
    return reinterpret_cast<AddFn>(g_add_next)(a, b) * 10;
}

// The code as it is now (the compiler would otherwise read the constants it was compiled with).
static bool code_is(const unsigned char* code, const unsigned char* expected, size_t n) {
    const volatile unsigned char* p = code;
    for (size_t i = 0; i < n; ++i)
        if (p[i] != expected[i]) return false;
    return true;
}

// Where the 32-bit jump at the start of a hooked function goes.
static uintptr_t jump_target(const unsigned char* code) {
    const volatile unsigned char* p = code;
    if (p[0] != 0xE9) return 0;
    uint32_t rel = 0;
    for (int i = 0; i < 4; ++i) rel |= uint32_t(p[1 + i]) << (8 * i);
    return reinterpret_cast<uintptr_t>(code) + 5 + int64_t(int32_t(rel));
}

static HMODULE module_at(uintptr_t p) {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(p), &m);
    return m;
}

// Reserves all free memory within `reach` of `p`, as in a process whose modules leave none.
static std::vector<void*> fill_free_memory(uintptr_t p, uintptr_t reach) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uintptr_t grain = si.dwAllocationGranularity, lo = p - reach, hi = p + reach;
    std::vector<void*> blocks;
    for (uintptr_t a = lo; a < hi;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(reinterpret_cast<void*>(a), &mbi, sizeof(mbi))) break;
        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress), end = base + mbi.RegionSize;
        if (mbi.State == MEM_FREE) {
            const uintptr_t first = (std::max(base, lo) + grain - 1) / grain * grain, last = std::min(end, hi);
            if (last > first)
                if (void* b = VirtualAlloc(reinterpret_cast<void*>(first), last - first, MEM_RESERVE, PAGE_NOACCESS)) blocks.push_back(b);
        }
        if (end <= a) break;
        a = end;
    }
    return blocks;
}

static void release(std::vector<void*>& blocks) {
    for (void* b : blocks) VirtualFree(b, 0, MEM_RELEASE);
    blocks.clear();
}

// MinHook while there is free memory near a function; a far hook (relay in memory 1 to 2 GB away, or in the unused
// end of the module's code) when there is none; nothing for a function that starts with a relative address.
static int check_far_hooks() {
    using namespace r2w;
    const auto add = reinterpret_cast<AddFn>(const_cast<unsigned char*>(kAdd));
    void* target = const_cast<unsigned char*>(kAdd);
    void* detour = reinterpret_cast<void*>(&add_detour);
    const uintptr_t t = reinterpret_cast<uintptr_t>(target);
    const HMODULE exe = GetModuleHandleW(nullptr);
    static const unsigned char add_start[5] = {0x40, 0x55, 0x53, 0x56, 0x57}, relative_start[5] = {0x48, 0x8B, 0x05, 0x00, 0x00};
    REQUIRE(add(2, 3) == 5);

    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    REQUIRE(add(2, 3) == 50 && g_add_calls == 1);
    hooks::shutdown();
    REQUIRE(add(2, 3) == 5 && code_is(kAdd, add_start, 5));

    std::vector<void*> blocks = fill_free_memory(t, 0x80100000);
    REQUIRE(!blocks.empty());
    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    const uintptr_t cave = jump_target(kAdd);
    REQUIRE(cave && module_at(cave) == exe);
    REQUIRE(add(4, 5) == 90 && g_add_calls == 2);
    void* relative_next = nullptr;
    REQUIRE(!hooks::hook_function(const_cast<unsigned char*>(kRelative), detour, &relative_next, "relative test function"));
    REQUIRE(!relative_next && code_is(kRelative, relative_start, 5));
    hooks::shutdown();
    REQUIRE(add(4, 5) == 9 && code_is(kAdd, add_start, 5));
    release(blocks);

    blocks = fill_free_memory(t, 0x40100000);
    REQUIRE(!blocks.empty());
    REQUIRE(hooks::init());
    REQUIRE(hooks::hook_function(target, detour, &g_add_next, "test function"));
    const uintptr_t fresh = jump_target(kAdd);
    const uint64_t distance = fresh > t ? fresh - t : t - fresh;
    REQUIRE(fresh && !module_at(fresh) && distance > 0x40000000ull && distance < 0x80000000ull);
    REQUIRE(add(6, 7) == 130 && g_add_calls == 3);
    hooks::shutdown();
    REQUIRE(add(6, 7) == 13 && code_is(kAdd, add_start, 5));
    release(blocks);
    std::printf("Far hooks OK: MinHook nearby, relay in unused code bytes (+0x%llX), relay in memory %llu MB away, refused relative start\n",
                static_cast<unsigned long long>(cave - reinterpret_cast<uintptr_t>(exe)), static_cast<unsigned long long>(distance >> 20));
    return 0;
}

// Without a mod loader rewriting the listed paths, the folder of a module's mapped file (a device path turned back
// into a drive path) is the one the Windows loader lists.
static int check_module_folders() {
    using namespace r2w;
    const auto same = [](const std::wstring& a, const std::wstring& b) {
        return CompareStringOrdinal(a.c_str(), int(a.size()), b.c_str(), int(b.size()), TRUE) == CSTR_EQUAL;
    };
    const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
    REQUIRE(kernel);
    const std::wstring exe = module_folder(nullptr), system = module_folder(kernel);
    REQUIRE(exe.size() > 3 && exe[1] == L':' && exe.back() == L'\\');
    REQUIRE(same(exe, listed_module_folder(nullptr)));
    REQUIRE(same(system, listed_module_folder(kernel)));
    REQUIRE(path_folder(L"C:\\a\\b.dll") == L"C:\\a\\" && path_folder(L"b.dll").empty());
    REQUIRE(utf8(L"\u9b3c\u6b66\u8005") == "\xe9\xac\xbc\xe6\xad\xa6\xe8\x80\x85");
    std::printf("Module folders OK: %s, %s\n", utf8(exe).c_str(), utf8(system).c_str());
    return 0;
}

// A game can supply only a transient HUD-less colour, with no UI alpha.
// The source is overwritten immediately and a newer frame can be tagged before
// the matching Present. Only the rendered pictures may establish a difference mask.
static int check_transient_hud(ID3D12CommandQueue* queue, bool paired = false) {
    using namespace r2w;
    constexpr UINT w = 32, h = 16, pitch = 256, stride = pitch * (h + 2);
    constexpr auto format = DXGI_FORMAT_R8G8B8A8_UNORM;
    constexpr auto dest = D3D12_RESOURCE_STATE_COPY_DEST;
    constexpr auto copy = D3D12_RESOURCE_STATE_COPY_SOURCE;
    constexpr auto tagged = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | copy;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets() && ensure_inband_textures());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test FG picture");
    auto source = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test transient scene");
    auto padded = make_texture(w + 8, h + 2, format, D3D12_RESOURCE_FLAG_NONE, dest, L"Test scene with padding");
    auto upload = make_buffer(6 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Test HUD input");
    auto readback = make_buffer(2 * stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Test HUD readback");
    REQUIRE(back && source && padded && upload && readback);
    g_settings = Settings{};
    g_settings.hud_dilate = 0;
    g_fg = {};
    g_fg.on = g_fg.by_index = true;
    // At startup the game can already supply temporary scene tags before
    // the first FG evaluation tells us to keep a copy. Only bridge that gap.
    {
        Prep p{};
        CamParams cam{};
        cam.grouped = true;
        g_frame.color_time = 0;
        g_fg.started = qpc_now();
        hooks::g_info.sl_hudless_qpc = 0;
        REQUIRE(!protect_unmasked_picture(p, cam));
        hooks::g_info.sl_hudless_qpc = g_fg.started;
        REQUIRE(protect_unmasked_picture(p, cam));
        g_settings.hud_streamline = false;
        REQUIRE(!protect_unmasked_picture(p, cam));
        g_settings.hud_streamline = true;
        g_fg.started -= qpc_freq();
        REQUIRE(!protect_unmasked_picture(p, cam));
        hooks::g_info.sl_hudless_qpc = 0;
        g_frame.color_time = qpc_now();
        REQUIRE(protect_unmasked_picture(p, cam));
        g_frame.color_time -= qpc_freq();
        REQUIRE(!protect_unmasked_picture(p, cam));
    }
    const auto covered = [paired](UINT x, UINT y, UINT group) {
        return (x < 5 && y >= 11) || (x >= 9 && x <= 22 && y == 13) ||
               (x < 8 && y == 3 + (paired && group >= 3 && group < 5 ? 2 : 0));
    };
    // Warm up, exercise both modes for a full group each, then a dropped
    // original and a long group whose sixth picture is still interpolated.
    constexpr uint32_t first = 8000;
    constexpr UINT sizes[] = {1, 6, 6, 6, 5, 6, 7, 6, 6, 6, 6, 1};
    TagEntry late_draw;
    int late_slot = -1;
    const auto scene = [first](UINT frame) { return 0xff001000u + (frame - first + 1) * 0x1000u; };
    UINT group = 0, pos = 0;
    for (UINT i = 0; group < std::size(sizes); ++i) {
        const bool seed = group == 0, own = group == 3 || group == 4 || group == 7 || (paired && group >= 5 && group <= 9);
        const bool regular = group == std::size(sizes) - 1;
        const bool to_regular = group == std::size(sizes) - 2 && pos == 5;
        const bool crop = group == 2 || group == 3;
        const bool visible = group < 8 || (!paired && group == 8 && pos < 5) || group >= 10;
        const uint32_t index = first - 1 + group;
        const bool last = pos + 1 == sizes[group];
        g_overlay_mode = own;
        g_settings.present_mode = own ? 1 : 0;
        g_presents = i + 2;
        if (regular) {
            REQUIRE(g_fg.tag_copied == 10 && g_fg.differences == (paired ? 11 : 9) && g_fg.masks == 0);
            REQUIRE(g_fg.draws == (paired ? 10 : 0) && g_fg.rejected == (paired ? 3 : 1));
            REQUIRE(g_fg.rejected_draws == (paired ? 2 : 0));
            track_fg();
            REQUIRE(!g_fg.on && !g_frame.last_ui_ok && !g_frame.previous_ok && !g_frame.color_ok);
            for (const auto& e : g_tags_hudless.e) REQUIRE(!e.snapshot);
            for (const auto& e : g_tags_draw.e) REQUIRE(!e.snapshot);
        } else {
            g_fg.index = index;
            g_fg.cadence.next(index);
            if (group == 1) g_fg.cadence.size = g_fg.cadence.estimate = 6;  // already learned from the markers
            REQUIRE(g_fg.cadence.place == pos && (seed || g_fg.cadence.size == 6));
            hooks::g_info.fg_qpc = qpc_now();
        }
        if (paired && group == 6) {
            // The exact draw arrives after the estimate on picture six. It must
            // replace the estimate without erasing the adjacent valid fallback.
            if (!pos) {
                for (int k = kTagRing; k < kTagRing + kSlots; ++k) {
                    auto& e = g_tags_draw.e[k];
                    if (e.res && e.index == index && (!late_draw.res || e.qpc > late_draw.qpc)) {
                        late_draw = e;
                        late_slot = k;
                    }
                }
                REQUIRE(late_slot >= 0);
                g_tags_draw.e[late_slot] = {};
            } else if (last) {
                REQUIRE(g_frame.previous_ok && !g_frame.draw_ui && g_frame.mask_index == index);
                g_tags_draw.e[late_slot] = std::move(late_draw);
            }
        }
        if (group == 10 && !pos) {
            // A token can be reused on resume. Never trust cached pixels for
            // that token after a long interruption, even with fresh markers.
            g_frame.color_index = g_frame.mask_index = index;
            g_frame.color_time -= qpc_freq();
            g_frame.mask_time -= qpc_freq();
        }
        const uint32_t rendered = scene(index);
        // Every displayed picture can be different from the tagged scene, even
        // where the marker cadence says "original". Only the UI survives.
        const uint32_t bg = regular || (!paired && last && sizes[group] >= 6) ? rendered : 0xff300000u + pos * 0x100000u;
        const uint32_t text = 0xff000080u + (i * 13 % 128);
        void* ptr = nullptr;
        REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
        auto* pixels = static_cast<uint32_t*>(ptr);
        std::fill_n(pixels, 6 * stride / 4, 0xfff0f0f0u);
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
            const UINT k = y * pitch / 4 + x;
            const UINT offset = crop ? pitch / 4 + 4 : 0;
            pixels[k] = visible && covered(x, y, group) ? text : bg;
            pixels[stride / 4 + offset + k] = scene(index + 1);
            pixels[2 * stride / 4 + offset + k] = scene(index + 2);
            for (UINT ahead = 1; ahead <= 2; ++ahead) {
                const UINT next = group + ahead;
                const bool ui = (next < 8 || next >= 10) && covered(x, y, next);
                // Two consecutive mismatches: use the last good coverage once,
                // then protect the whole current picture. A valid empty mask clears both.
                pixels[(3 + ahead) * stride / 4 + k] = (next == 6 || next == 7) ? 0xffbbaaccu :
                                                      ui ? 0xff0000ffu : scene(index + ahead);
            }
        }
        upload->Unmap(0, nullptr);
        Prep p{};
        p.frame = g_presents.load();
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st{};
        REQUIRE(begin_frame(p, st));
        auto* list = p.L;
        const auto fill = [&](ID3D12Resource* tex, UINT slot) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = slot * stride;
            const auto d = tex->GetDesc();
            from.PlacedFootprint.Footprint = {format, UINT(d.Width), d.Height, 1, pitch};
            to.pResource = tex;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        };
        if (last && !regular) {
            auto* src = crop ? padded.Get() : source.Get();
            if (to_regular) {
                hooks::g_info.fg_qpc = 0;
                ++g_presents;
            }
            for (UINT ahead = 1; ahead <= (to_regular ? 1u : 2u); ++ahead) {
                fill(src, ahead);
                barrier(list, src, dest, tagged);
                SlTag t{};
                t.type = 2;
                t.has_index = !to_regular;
                t.index = index + ahead;
                t.list = list;
                t.resource = src;
                t.extent[0] = crop ? 1 : 0;
                t.extent[1] = crop ? 4 : 0;
                t.extent[2] = w;
                t.extent[3] = h;
                t.state = tagged;
                g_warp.on_sl_tag(t);
                barrier(list, src, tagged, dest);
                if (paired && !to_regular) {
                    REQUIRE(t_hud_draw.tagged && t_hud_draw.index == t.index);
                    auto* finished = source.Get();
                    fill(finished, 3 + ahead);
                    const uint64_t target = reinterpret_cast<uint64_t>(finished);
                    t_hud_draw.copy(list, target);
                    t_hud_draw.begin(&t, target);
                    t_hud_draw.draw(list, target, true);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.begin(list, target);
                    t_hud_draw.draw(&t, target, true);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.draw(list, target, true);
                    t_hud_draw.draw(list, target, false);
                    REQUIRE(!t_hud_draw.finished(list, target));
                    t_hud_draw.copy(list, target);
                    t_hud_draw.begin(list, target);
                    t_hud_draw.draw(list, target, true);
                    REQUIRE(t_hud_draw.finished(list, target) && !t_hud_draw.finished(&t, target));
                    barrier(list, finished, dest, D3D12_RESOURCE_STATE_COMMON);
                    const int64_t scene_tag = t_hud_draw.tagged;
                    if (!g_warp.capture_hud_draw(list, finished, D3D12_RESOURCE_STATE_COMMON)) {
                        std::fprintf(stderr, "Missing draw for frame %u during group %u, fence %llu\n", t.index, group, g_dev.fence_next);
                        for (const auto& e : g_tags_draw.e)
                            if (e.res) std::fprintf(stderr, "  stored frame %u reserved through %llu\n", e.index, e.read_until);
                        REQUIRE(false);
                    }
                    REQUIRE(!t_hud_draw.tagged);
                    TagEntry mismatch{};
                    REQUIRE(pick_fg_tag(g_tags_draw, t.index, 0, mismatch, scene_tag - 1) != FgTag::found && !mismatch.res);
                    for (const auto& e : g_tags_draw.e)
                        if (e.scene_tag == scene_tag) REQUIRE(!e.read_until);
                    barrier(list, finished, D3D12_RESOURCE_STATE_COMMON, dest);
                    fill(finished, 3);
                }
            }
            fill(src, 3);
        }
        if (regular) {
            REQUIRE(p.hud_source == HudSource::streamline && p.hudless && !p.sl_res);
        } else if (!seed) {
            REQUIRE(p.hud_match == 2 && p.hudless && p.sl_index == index);
            REQUIRE((p.sl_res != nullptr) == (pos == 0) && p.sl_res.Get() != source.Get() && p.sl_res.Get() != padded.Get());
        }
        auto& f = g_frame;
        auto& set = f.sets[0];
        auto* color = own ? set.color.Get() : f.gen.Get();
        auto* ui = own ? set.ui.Get() : f.ui.Get();
        fill(back.Get(), 0);
        barrier(list, back.Get(), dest, D3D12_RESOURCE_STATE_PRESENT);
        record_common(p, ui, own ? set.mask.Get() : f.mask.Get(), own ? set.depth.Get() : f.depth.Get(), dest);
        const bool late = paired && group == 6;
        const bool measured = regular || (!seed && (late ? pos >= 5 : pos == (paired ? 0 : 5)));
        const bool protected_ui = (paired ? !seed : (group >= 2 && group < 10)) || measured;
        REQUIRE((p.hud_draw != nullptr) == (paired && !regular && !seed && (late ? last : !pos)));
        if (late && last) REQUIRE(f.draw_ui && f.previous_ok && f.previous_index == index - 1);
        if (!regular) {
            CamParams c{};
            c.grouped = true;
            c.first_shown = qpc_now();
            c.extra_yaw = 0.1f;
            c.refresh.lead = qpc_freq() / 100;
            const bool expect_guard = !protected_ui && !seed;
            REQUIRE(protect_unmasked_picture(p, c) == expect_guard);
            if (expect_guard) {
                REQUIRE(!c.extra_yaw && !c.refresh.lead);
                GroupRefresh repeat{};
                for (int j = 0; j < 6; ++j) {
                    const auto v = presenter_view(c.first_shown + j * qpc_freq() / 240, c, &repeat);
                    REQUIRE(!v.yaw && !v.pitch && !v.eye[0] && !v.eye[1] && !v.eye[2]);
                }
                g_settings.hud_enable = false;
                REQUIRE(!protect_unmasked_picture(p, c));
                g_settings.hud_enable = true;
            }
        }
        if (p.hud_used != protected_ui) std::fprintf(stderr, "HUD mismatch in group %u at picture %u\n", group, pos + 1);
        REQUIRE(p.hud_measured == measured && p.hud_used == protected_ui);
        // The panel reports the source of the mask in use, including the brief
        // estimate before a late pair arrives and the return to ordinary frames.
        make_cam(p, st);
        REQUIRE(!st.fg_native_ui);
        REQUIRE(st.fg_paired_ui == (paired && !seed && !regular && !(late && pos == 5)));
        REQUIRE(st.fg_reused_ui == (protected_ui && !regular && (!paired || late) && pos < 5));
        if (protected_ui) {
            if (regular) color = p.hudless;
            else REQUIRE(record_compose(p, color, ui, kNpsr));
            const auto read = [&](ID3D12Resource* tex, D3D12_RESOURCE_STATES state, UINT offset) {
                D3D12_TEXTURE_COPY_LOCATION from{}, to{};
                from.pResource = tex;
                to.pResource = readback.Get();
                to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                to.PlacedFootprint.Offset = offset;
                to.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, pitch};
                barrier(list, tex, state, copy);
                list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
                barrier(list, tex, copy, state);
            };
            read(color, kNpsr, 0);
            read(ui, kAllSrv, stride);
        }
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        if (protected_ui) {
            REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &ptr)));
            for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
                const auto rgb = static_cast<const uint32_t*>(ptr)[y * pitch / 4 + x];
                const auto* rgba = static_cast<const uint16_t*>(ptr) + (stride + y * pitch) / 2 + x * 4;
                const bool hud = visible && covered(x, y, group);
                const bool hold = paired && group == 7;
                const uint32_t want = hud ? (hold ? text : rendered) : bg;
                if (rgb != want) std::fprintf(stderr, "HUD colour mismatch in group %u at picture %u, %u,%u\n", group, pos + 1, x, y);
                REQUIRE(rgb == want);
                REQUIRE(rgba[3] == (hud || hold ? 0x3c00 : 0));
                const auto r = DirectX::PackedVector::XMConvertHalfToFloat(rgba[0]);
                REQUIRE(std::fabs(r - (hud ? float(text & 255) / 255.0f : 0.0f)) < 0.001f);
            }
            readback->Unmap(0, nullptr);
        }
        if (last) {
            ++group;
            pos = 0;
        } else ++pos;
    }
    g_overlay_mode = false;
    g_settings = Settings{};
    std::puts(paired ? "Paired HUD OK: startup, late draws, shifted markers, moving UI, consecutive rejects, reused tokens, both modes" :
                       "Transient HUD OK: 6x, overwrite, render ahead, crop, short/long groups, both modes, vanishing UI, expiry, FG off");
    return 0;
}

int main() {
    using namespace r2w;
    REQUIRE(check_module_folders() == 0);
    REQUIRE(check_far_hooks() == 0);
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) debug->EnableDebugLayer();
    ComPtr<ID3D12Device> device;
    REQUIRE(SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))));
    ComPtr<ID3D12InfoQueue> messages;
    device.As(&messages);
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC q{};
    REQUIRE(SUCCEEDED(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue))));
    g_ngx_device = device;
    char why[256]{};
    REQUIRE(init_device(device.Get(), why, sizeof(why)));
    stop_latch();
    REQUIRE(check_edges(queue.Get()) == 0);
    REQUIRE(check_character(queue.Get()) == 0);
    REQUIRE(check_transient_hud(queue.Get()) == 0);
    REQUIRE(check_transient_hud(queue.Get(), true) == 0);
    constexpr UINT w = 32, h = 16;
    constexpr auto format = DXGI_FORMAT_R10G10B10A2_UNORM;
    constexpr auto writable = D3D12_RESOURCE_STATE_COPY_DEST;
    REQUIRE(ensure_frame(w, h, format) && ensure_sets());
    auto back = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, writable, L"Test picture");
    auto scene = make_texture(w, h, format, D3D12_RESOURCE_FLAG_NONE, writable, L"Test scene");
    auto ui = make_texture(w, h, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D12_RESOURCE_FLAG_NONE, writable, L"Test UI");
    auto depth = make_texture(w, h, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, writable, L"Test depth");
    constexpr UINT stride = 256 * h;
    auto upload = make_buffer(5 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Test input");
    auto readback = make_buffer(2 * stride, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE,
                                D3D12_RESOURCE_STATE_COPY_DEST, L"Test readback");
    REQUIRE(back && scene && ui && depth && upload && readback);
    void* mapped = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &mapped)));
    auto* pixels = static_cast<uint32_t*>(mapped);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const UINT k = 64 * y + x;
            pixels[k] = 0xc00003ff;
            pixels[stride / 4 + k] = 0xc00ffc00;
            pixels[2 * stride / 4 + k] = x < 8 ? 0xff000000 : 0;
            pixels[3 * stride / 4 + k] = 0xff000000;
            pixels[4 * stride / 4 + k] = 0x3f000000; // 0.5f
        }
    upload->Unmap(0, nullptr);
    g_fg.on = g_fg.by_index = true;
    g_settings.hud_dilate = 0;
    g_settings.use_depth = true;
    g_settings.pivot_mode = 1;
    Set& out = g_frame.sets[0];
    // The picture is red, the HUD-less scene green: what Latewarp moves turns green where the HUD mask is. The game's
    // depth is 0.5 when a picture should read it (0.500125 in the warp's projection), else something else.
    struct Step {
        uint32_t frame;              // the game frame of this picture
        int tags;                    // tags sent just before it: 0 none, 1 its own frame's, 2 only a later frame's
        bool ui;                     // ... with the UI alpha
        bool narrow;                 // the UI alpha covers only x < 8 (else the whole screen)
        int match;                   // expected p.hud_match: 2 its own frame's HUD-less picture, 1 an earlier frame's
        bool reads_ui, reads_depth;  // expected: it reads the game's UI alpha / depth texture
        int green;                   // expected green: 0 nowhere, 1 the strip x < 8, 2 everywhere
        uint32_t size;               // pictures per game frame (1: every picture is a rendered one)
    };
    const Step steps[] = {
        {1, 1, true, true, 2, true, true, 1, 6},     // its own tags
        {1, 0, false, true, 2, false, false, 1, 6},  // its next picture: the snapshots (the game's depth now differs)
        {2, 1, true, false, 2, true, true, 2, 6},    // UI alpha over the whole screen (a menu): it stays in place
        {3, 0, false, true, 1, false, false, 2, 6},  // not tagged yet: frame 2's snapshots stand in
        {3, 1, true, true, 2, true, true, 1, 6},     // tagged by its next picture: its own
        {4, 2, true, true, 1, false, false, 1, 6},   // only frame 5 tagged: frame 3's snapshots stand in
        {6, 1, false, true, 2, false, true, 0, 1},   // no UI alpha: the difference mask covers too much, not used
        {7, 1, false, true, 2, false, true, 0, 1},
    };
    constexpr UINT kSteps = UINT(sizeof(steps) / sizeof(steps[0]));
    for (UINT i = 0; i <= kSteps; ++i) {
        const bool regular = i == kSteps;  // frame generation stopped
        const Step s = regular ? Step{0, 1, false, true, 1, false, true, 0, 1} : steps[i];
        if (regular) {
            REQUIRE(g_fg.tag_first == 4 && g_fg.tag_not_yet == 1 && g_fg.tag_late == 1 && g_fg.tag_newer == 1);
            REQUIRE(g_fg.reused == 2);
            for (auto& e : g_tags_hudless.e) e.qpc = 0;
            track_fg();
            REQUIRE(!g_fg.on && !g_frame.last_ui_ok && !g_frame.depth_ok);
            TagEntry expired;
            REQUIRE(!pick_tag(g_tags_hudless, i, false, 0, expired, true));
            ++g_fg.index;
        } else {
            g_fg.index = s.frame;
        }
        g_fg.cadence.next(g_fg.index);
        g_fg.cadence.size = s.size;
        g_presents = i;
        SlTag tag{};
        tag.has_index = tag.until_present = true;
        tag.index = g_fg.index + (s.tags == 2 ? 1 : 0);
        tag.state = kAllSrv;
        if (s.tags) {
            tag.resource = scene.Get();
            tag.type = 2;
            g_warp.on_sl_tag(tag);
            tag.resource = depth.Get();
            tag.type = 0;
            g_warp.on_sl_tag(tag);
            if (s.ui) {
                tag.resource = ui.Get();
                tag.type = 23;
                g_warp.on_sl_tag(tag);
            }
        }
        Prep p{};
        p.frame = i;
        p.w = w;
        p.h = h;
        p.bb = back.Get();
        WarpStatus st;
        REQUIRE(begin_frame(p, st));
        REQUIRE(p.hudless != nullptr);
        REQUIRE(regular || p.hud_match == s.match);
        REQUIRE((p.sl_ui.res != nullptr) == s.reads_ui);
        REQUIRE((p.sl_depth.res != nullptr) == s.reads_depth);
        p.cam_match = 2;
        p.cam.depth_ok = true;
        p.cam.lin_a = 0;
        p.cam.lin_b = 0.1f;
        auto* list = p.L;
        const auto fill = [&](ID3D12Resource* tex, UINT slot) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = slot * stride;
            from.PlacedFootprint.Footprint = {tex->GetDesc().Format, w, h, 1, 256};
            to.pResource = tex;
            to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        };
        fill(back.Get(), 0);
        fill(scene.Get(), 1);
        fill(ui.Get(), s.narrow ? 2 : 3);
        fill(depth.Get(), s.reads_depth ? 4 : 0);
        barrier(list, back.Get(), writable, D3D12_RESOURCE_STATE_PRESENT);
        barrier(list, scene.Get(), writable, kAllSrv);
        barrier(list, ui.Get(), writable, kAllSrv);
        barrier(list, depth.Get(), writable, kAllSrv);
        record_common(p, out.ui.Get(), out.mask.Get(), out.depth.Get(), writable);
        REQUIRE(p.depth_source == DepthSource::streamline);
        if (regular) {
            REQUIRE(p.hud_used);
            record_copy(list, g_frame.bb_copy.Get(), kNpsr, out.color.Get());
        } else {
            REQUIRE(record_compose(p, out.color.Get(), out.ui.Get(), kNpsr));
        }
        barrier(list, scene.Get(), kAllSrv, writable);
        barrier(list, ui.Get(), kAllSrv, writable);
        barrier(list, depth.Get(), kAllSrv, writable);
        barrier(list, out.color.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
        src.pResource = out.color.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.pResource = readback.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dst.PlacedFootprint.Footprint = {format, w, h, 1, 256};
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(list, out.color.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
        barrier(list, out.depth.Get(), kNpsr, D3D12_RESOURCE_STATE_COPY_SOURCE);
        src.pResource = out.depth.Get();
        dst.PlacedFootprint.Offset = stride;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        barrier(list, out.depth.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kNpsr);
        REQUIRE(SUCCEEDED(list->Close()));
        ID3D12CommandList* lists[] = {p.slot->exec};
        queue->ExecuteCommandLists(1, lists);
        p.slot->fence_value = ++g_dev.fence_next;
        REQUIRE(SUCCEEDED(queue->Signal(g_dev.fence.Get(), p.slot->fence_value)));
        wait_idle();
        REQUIRE(g_dev.fence->GetCompletedValue() == p.slot->fence_value);
        void* data = nullptr;
        REQUIRE(SUCCEEDED(readback->Map(0, nullptr, &data)));
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                const auto pixel = static_cast<const uint32_t*>(data)[64 * y + x];
                const bool green = s.green == 2 || (s.green == 1 && x < 8);
                if ((pixel & 0x3fffffff) != (green ? 1023u << 10 : 1023u)) std::fprintf(stderr, "step %u, pixel %u,%u\n", i, x, y);
                REQUIRE((pixel & 0x3fffffff) == (green ? 1023u << 10 : 1023u));
                const auto z = static_cast<const float*>(data)[stride / 4 + 64 * y + x];
                if (std::fabs(z - 0.500125f) >= 0.00001f) std::fprintf(stderr, "step %u, depth %g at %u,%u\n", i, z, x, y);
                REQUIRE(std::fabs(z - 0.500125f) < 0.00001f);
            }
        readback->Unmap(0, nullptr);
    }
    teardown();
    REQUIRE(check_game_view() == 0);
    REQUIRE(check_group_views() == 0);
    REQUIRE(check_clean_route() == 0);
    REQUIRE(check_direct_views() == 0);
    REQUIRE(check_dynamic_groups() == 0);
    if (messages) {
        bool ok = true;
        for (UINT64 i = 0; i < messages->GetNumStoredMessages(); ++i) {
            SIZE_T size = 0;
            messages->GetMessage(i, nullptr, &size);
            std::vector<char> bytes(size);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
            REQUIRE(SUCCEEDED(messages->GetMessage(i, msg, &size)));
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                std::fprintf(stderr, "%s\n", msg->pDescription);
                ok = false;
            }
        }
        REQUIRE(ok);
    }
    std::printf("Composite pixels, late and missing tags, snapshot reuse and FG reset OK, D3D12 debug layer %s\n",
                messages ? "clean" : "unavailable");
    return 0;
}
