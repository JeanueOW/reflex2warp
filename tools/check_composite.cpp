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
    Set& out = g_frame.sets[0];
    enum Mode { vectors, zero_vectors, wrong_frame, reset, off, turns_only, no_depth, fg, cached, stale, first_person, in_game, no_pivot };
    for (int mode = vectors; mode <= no_pivot; ++mode) {
        g_fg.on = mode == fg || mode == cached || mode == stale;
        g_fg.by_index = true;
        g_fg.index = mode == cached ? fg + 10 : mode == stale ? fg + 11 : mode + 10;
        g_fg.cadence.next(g_fg.index);
        g_overlay_mode = mode != in_game;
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
        record_common(p, out.ui.Get(), out.mask.Get(), out.depth.Get(), dest);
        barrier(list, depth.Get(), kAllSrv, dest);
        barrier(list, mv.Get(), kAllSrv, dest);
        const bool active = mode <= reset || g_fg.on;
        const bool motion = mode == vectors || mode == fg || mode == cached;
        REQUIRE(p.character_mask == active && p.character_motion == (motion || mode == zero_vectors));
        REQUIRE(p.masked == (active || mode == first_person));
        REQUIRE((p.slot->held[5] != nullptr) == (mode == vectors || mode == zero_vectors || mode == fg));
        if (active) {
            barrier(list, out.mask.Get(), kAllSrv, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION from{}, to{};
            from.pResource = out.mask.Get();
            to.pResource = readback.Get();
            to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            to.PlacedFootprint.Footprint = {kMaskFormat, w, h, 1, w};
            list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            barrier(list, out.mask.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, kAllSrv);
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
    std::puts("Character mask OK: no FG, motion, depth fallback, off, first person, FG, cached and stale depth");
    return 0;
}

int main() {
    using namespace r2w;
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
