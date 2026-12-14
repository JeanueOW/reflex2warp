// Exercise the actual capture and composition passes on synthetic D3D12 textures.
// No game, ReShade runtime, hooks or NGX feature are started.
#include "../src/warp.cpp"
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
    auto mv = make_texture(w, h, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, dest, L"Motion");
    auto upload = make_buffer(3 * stride, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE,
                              D3D12_RESOURCE_STATE_GENERIC_READ, L"Foreground test input");
    auto readback = make_buffer(w * h, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, dest, L"Mask readback");
    REQUIRE(back && depth && mv && upload && readback);
    void* ptr = nullptr;
    REQUIRE(SUCCEEDED(upload->Map(0, nullptr, &ptr)));
    auto* data = static_cast<float*>(ptr);
    auto* flow = reinterpret_cast<DirectX::PackedVector::XMHALF2*>(data + 2 * w * h);
    const auto body = [](UINT x, UINT y) { return x >= 77 && x < 109 && y >= 42 && y < 117; };
    const auto detail = [](UINT x, UINT y) { return x >= 112 && x < 124 && y >= 20 && y < 33; };
    const auto post = [](UINT x, UINT y) { return x >= 172 && x < 181 && y >= 42 && y < 103; };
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
    enum Mode { vectors, zero_vectors, wrong_frame, reset, off, turns_only, no_depth, fg, cached, stale, first_person, in_game, no_pivot };
    for (int mode = vectors; mode <= no_pivot; ++mode) {
        g_fg.on = mode == fg || mode == cached || mode == stale;
        g_fg.by_index = true;
        g_fg.index = mode == cached ? fg + 10 : mode == stale ? fg + 11 : mode + 10;
        g_fg.cadence.next(g_fg.index);
        g_overlay_mode = mode != in_game && !g_fg.on;
        g_settings.present_mode = g_overlay_mode ? 1 : 0;
        g_settings.protect_character = mode != off;
        g_settings.warp_movement_third_person = mode != turns_only;
        g_settings.use_depth = mode != no_depth;
        g_settings.pivot_mode = mode == first_person ? 1 : mode == no_pivot ? 0 : 2;
        g_presents = mode;
        SlTag t{};
        t.has_index = t.until_present = true;
        t.index = g_fg.index;
        t.resource = depth.Get();
        t.state = kAllSrv;
        if (mode != cached && mode != stale) {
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
        p.cam_match = 2;
        p.cam.has_index = p.cam.depth_ok = true;
        p.cam.index = g_fg.index;
        p.cam.motion_ok = mode != reset;
        p.cam.lin_b = 0.1f;
        p.cam.mv_scale[0] = 1.0f / w;
        p.cam.mv_scale[1] = 1.0f / h;
        for (int i = 0; i < 16; i += 5) p.cam.clip_to_prev[i] = 1.0f;
        p.cam.clip_to_prev[8] = 4.0f;
        auto* list = p.L;
        const auto fill = [&](ID3D12Resource* r, UINT offset, UINT row, D3D12_RESOURCE_STATES state) {
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = upload.Get();
            from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            from.PlacedFootprint.Offset = offset;
            from.PlacedFootprint.Footprint = {r->GetDesc().Format, w, h, 1, row};
            to.pResource = r;
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, r, dest, state);
        };
        fill(back.Get(), 0, pitch, D3D12_RESOURCE_STATE_PRESENT);
        fill(depth.Get(), stride, pitch, kAllSrv);
        fill(mv.Get(), mode == zero_vectors ? 0 : 2 * stride, pitch, kAllSrv);
        Set& out = g_frame.sets[0];
        auto* mask = g_overlay_mode ? out.mask.Get() : g_frame.mask.Get();
        if (g_overlay_mode)
            record_common(p, out.ui.Get(), mask, out.depth.Get(), dest);
        else
            record_common(p, g_frame.ui.Get(), mask, g_frame.depth.Get(), dest);
        barrier(list, depth.Get(), kAllSrv, dest);
        barrier(list, mv.Get(), kAllSrv, dest);
        // A camera that only turns around the character keeps it out of the warp too.
        const bool active = mode <= reset || mode == turns_only || g_fg.on || mode == in_game;
        const bool motion = mode == vectors || mode == turns_only || mode == fg || mode == cached || mode == in_game;
        REQUIRE(p.character_mask == active && p.character_motion == (motion || mode == zero_vectors));
        REQUIRE(p.masked == (active || mode == first_person));
        REQUIRE((p.slot->held[5] != nullptr) ==
                (mode == vectors || mode == zero_vectors || mode == turns_only || mode == fg || mode == in_game));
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
                            expected |= body(x + i, y + j) || (motion ? detail(x + i, y + j) : post(x + i, y + j));
                    if (actual != expected) std::fprintf(stderr, "mask mode %d pixel %u,%u\n", mode, x, y);
                    REQUIRE(actual == expected);
                }
            readback->Unmap(0, nullptr);
        }
    }
    g_settings = Settings{};
    g_overlay_mode = false;
    g_fg = {};
    g_tags_depth = g_tags_motion = {};
    std::puts("Character mask OK: no FG, motion, depth fallback, off, turns only, first person, FG, cached and stale depth");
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
    REQUIRE(a.base.ok && game_target(p, a, target) && target.follow && target.move);
    REQUIRE(game_view(start, a, target, 0, 0).yaw == 0);
    const CamParams b = pose(1, 0.036f, 0.012f);
    const auto v = game_view(start + dt, a, target, 0, 0);
    REQUIRE(std::fabs(v.yaw - 0.036f) < 1e-5f && std::fabs(v.eye[0] - 0.012f) < 1e-5f);
    REQUIRE(g_turn_source.load() == 2);
    REQUIRE(std::fabs(game_view(start + dt, a, target, 5, 0).yaw - 0.01f) < 1e-6f);
    REQUIRE(game_view(start + dt + dt / 2, b, target, 0, 0).yaw > 0.01f);  // extrapolate a stick turn
    REQUIRE(!game_view(start + dt, a, target, 0, 0).sampled);  // live, no FG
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
    g_fg.cadence.size = 6;
    g_fg.prev_ok = false;
    REQUIRE(!game_target(p, b, target));
    g_fg.prev_ok = true;
    g_fg.current.base.pos[0] = 100;
    REQUIRE(!game_target(p, b, target));
    g_fg = {};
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
    std::puts("In-game views OK: gamepad, latch, mouse fallback, stop, 2x/6x timing, cuts and orbit limits");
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

int main() {
    using namespace r2w;
    REQUIRE(check_module_folders() == 0);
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
    REQUIRE(check_clean_route() == 0);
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
