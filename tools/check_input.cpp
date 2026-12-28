// Test the real packet and registration handlers with synthetic reports.
// Do not install input hooks or change the user's mouse registration.
#define R2W_TEST_READER
#include "../src/input_client.cpp"
#include "../src/camera.h"
#include "../src/hooks.h"
#include "../src/settings.h"

#define REQUIRE(x) do { if (!(x)) { std::fprintf(stderr, "Mouse test failed at line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int check_input() {
    using namespace r2w;
    static RAWINPUTDEVICE captured[2]{};
    register_devices = [](PCRAWINPUTDEVICE devices, UINT n, UINT size) -> BOOL {
        std::memcpy(captured, devices, size * n);
        return TRUE;
    };
    mouse.window = HWND_MESSAGE;
    mouse.enabled = true;
    const RAWINPUTDEVICE devices[] = {{1, 6, 0, nullptr}, {1, 2, RIDEV_NOLEGACY, nullptr}};
    REQUIRE(on_register_raw_input_devices(devices, 2, sizeof(RAWINPUTDEVICE)));
    REQUIRE(!captured[0].hwndTarget && captured[0].usUsage == 6 && !captured[0].dwFlags);
    REQUIRE(captured[1].hwndTarget == HWND_MESSAGE && (captured[1].dwFlags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY);
    REQUIRE(g_input.in_process_active() && g_input.alive());

    RAWINPUT packet{}, out{};
    packet.header.dwType = RIM_TYPEMOUSE;
    packet.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
    auto& m = packet.data.mouse;
    m.lLastX = -31;
    m.lLastY = 17;
    m.usButtonFlags = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_WHEEL;
    m.usButtonData = USHORT(-WHEEL_DELTA);
    auto send = [&](int64_t time) { return reinterpret_cast<HRAWINPUT>(store_packet(packet, time)); };
    const auto a = send(17);
    int64_t x, y;
    g_input.read(x, y);
    REQUIRE(x == -31 && y == 17);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);
    m.lLastX = 31;
    m.lLastY = -17;
    m.usButtonFlags = RI_MOUSE_LEFT_BUTTON_UP;
    const auto b = send(18);
    m.usFlags = MOUSE_MOVE_ABSOLUTE;
    const auto c = send(19);
    REQUIRE(g_input.last_event_qpc() == 19 && g_input.events() == 3);
    g_input.read(x, y);
    REQUIRE(x == 0 && y == 0);
    UINT bytes = 0;
    const auto read = [&](HRAWINPUT token, UINT cmd, void* data) {
        return on_get_raw_input_data(token, cmd, data, &bytes, sizeof(RAWINPUTHEADER));
    };
    REQUIRE(read(a, RID_INPUT, nullptr) == 0 && bytes == packet.header.dwSize);
    REQUIRE(read(a, RID_HEADER, &out) == sizeof(RAWINPUTHEADER));
    bytes = 1;
    REQUIRE(read(a, RID_INPUT, &out) == UINT(-1) && bytes == packet.header.dwSize);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);
    REQUIRE(read(c, RID_INPUT, &out) == bytes && out.data.mouse.usFlags == MOUSE_MOVE_ABSOLUTE);
    REQUIRE(read(b, RID_INPUT, &out) == bytes && out.data.mouse.usButtonFlags == RI_MOUSE_LEFT_BUTTON_UP);
    REQUIRE(read(b, RID_INPUT, &out) == bytes);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);  // Reading b again cannot rewind c's prefix.
    REQUIRE(read(a, RID_INPUT, &out) == bytes && out.data.mouse.usButtonData == USHORT(-WHEEL_DELTA));
    REQUIRE(out.data.mouse.usButtonFlags == (RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_WHEEL));
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);

    // Skip five WM_INPUT messages, then read only the sixth report.
    m.usFlags = MOUSE_MOVE_RELATIVE;
    m.usButtonFlags = 0;
    for (int i = 0; i < 5; ++i) send(20 + i);
    const auto sixth = send(25);
    int64_t latest_x, latest_y;
    g_input.read(latest_x, latest_y);
    REQUIRE(latest_x == 186 && latest_y == -102);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);
    REQUIRE(read(sixth, RID_INPUT, &out) == bytes);
    g_input.read_consumed(x, y);
    REQUIRE(x == latest_x && y == latest_y);

    // A queued report after the sixth must not be included until the timeout.
    const int64_t consumed_at = mouse.last_consumed_qpc.load();
    const auto seventh = send(consumed_at + qpc_freq() * 149 / 1000);
    REQUIRE(read(sixth, RID_INPUT, &out) == bytes);
    REQUIRE(mouse.last_consumed_qpc.load() == consumed_at);
    g_input.read_consumed(x, y);
    REQUIRE(x == latest_x && y == latest_y);
    m.lLastX = -7 * 31;
    m.lLastY = 7 * 17;
    send(consumed_at + qpc_freq() * 151 / 1000);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);
    mouse.select(true);
    REQUIRE(mouse.took_seq == mouse.seq);
    REQUIRE(read(seventh, RID_INPUT, &out) == bytes);
    g_input.read_consumed(x, y);
    REQUIRE(x == 0 && y == 0);
    // At 10 counts/ms a 50% share of 20 ms advances the camera by 100 counts.
    {
        g_ahead.share = 0.5f;
        g_ahead.follows = g_ahead.trust_x = true;
        g_ahead.yaw = 0.001f;
        const auto ms = qpc_freq() / 1000;
        g_ahead.reach = 20 * ms;
        const auto now = qpc_now();
        g_ahead.able = now;
        m.lLastX = 10;
        m.lLastY = 0;
        HRAWINPUT last{};
        for (int i = 6; i >= 0; --i) last = send(now - i * ms);
        REQUIRE(read(last, RID_INPUT, &out) == bytes && out.data.mouse.lLastX == 110);
        g_input.read_consumed(x, y);
        REQUIRE(x == 170 && y == 0);
        const auto first = out;
        REQUIRE(read(last, RID_INPUT, &out) == bytes && !std::memcmp(&first, &out, bytes));
        send(now + ms);
        REQUIRE(g_ahead.x == 100);
        REQUIRE(lead_target(now + 10 * ms, 0).x == 0);
        // Advance the reports' clock without sleeping in the test.
        for (auto& report : mouse.arrivals) if (report.t) report.t -= 10 * ms;
        mouse.hand.t -= 10 * ms;
        const auto settle = reinterpret_cast<HRAWINPUT>(settle_packet(now, RIM_INPUT));
        REQUIRE(read(settle, RID_INPUT, &out) == bytes && out.data.mouse.lLastX == -100);
        g_input.read_consumed(x, y);
        REQUIRE(!g_ahead.x && x == 80 && y == 0 && mouse.acc_x == x);
        g_ahead.share = 0;
        REQUIRE(read(send(now), RID_INPUT, &out) == bytes && out.data.mouse.lLastX == 10);
        // The GPU gate check shares this client and expects the original zero origin.
        m.lLastX = -90;
        REQUIRE(read(send(now), RID_INPUT, &out) == bytes && mouse.acc_x == 0);
        g_ahead.follows = g_ahead.trust_x = false;
        g_ahead.reach = g_ahead.able = 0;
        g_ahead.yaw = 0;
    }
    restore_mouse();
    REQUIRE(!g_input.in_process_active() && !captured[0].hwndTarget && captured[0].dwFlags == RIDEV_NOLEGACY);
    mouse.enabled = false;
    mouse.window = nullptr;
    register_devices = nullptr;
    std::puts("Raw Input OK: registration, buttons, wheel, absolute motion, size, header, short buffer, duplicate, reordered and skipped reads, timeout, re-registration, Draw Ahead and settle");
    return 0;
}

// Which read of the mouse a game's camera follows: one that handles its messages before its simulation marker, and one
// that does so after it (UE4). Run last: it leaves a camera history behind.
int check_input_order() {
    using namespace r2w;
    register_devices = [](PCRAWINPUTDEVICE, UINT, UINT) -> BOOL { return TRUE; };
    mouse.window = HWND_MESSAGE;
    mouse.enabled = true;
    const RAWINPUTDEVICE device{1, 2, RIDEV_NOLEGACY, nullptr};
    REQUIRE(on_register_raw_input_devices(&device, 1, sizeof(device)) && g_input.in_process_active());
    RAWINPUT packet{}, out{};
    packet.header.dwType = RIM_TYPEMOUSE;
    packet.header.dwSize = sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE);
    auto& m = packet.data.mouse;
    UINT bytes = 0;
    uint32_t index = 700;
    double turned = 0;
    int64_t before = 0, unused;
    g_input.read_consumed(before, unused);
    double left = 0;  // counts a game that eases its camera has not turned by yet
    const auto play = [&](bool after, double share = 0) {
        int wrong = 0;
        for (int i = 0; i < 200; ++i, ++index) {
            // A hand that swings: the counts of neighbouring frames differ.
            m.usFlags = MOUSE_MOVE_RELATIVE;
            m.usButtonFlags = 0;
            m.lLastX = LONG(std::lround(60 * std::sin(i * 0.4)));
            m.lLastY = 0;
            const auto report = reinterpret_cast<HRAWINPUT>(store_packet(packet, qpc_now()));
            if (after) hooks::on_reflex_marker(0, index);
            bytes = sizeof(out);
            on_get_raw_input_data(report, RID_INPUT, &out, &bytes, sizeof(RAWINPUTHEADER));
            if (!after) hooks::on_reflex_marker(0, index);
            int64_t now;
            g_input.read_consumed(now, unused);
            const double owed = left + double(now - before);
            left = share * owed;
            turned += (owed - left) * 0.05 / 57.29577951308232;
            before = now;
            camera::FrameCam c;
            c.has_index = c.orientation_ok = true;
            c.index = index;
            c.vfov = 0.9f;
            c.aspect = 1.6f;
            c.qpc = qpc_now();
            c.fwd[0] = float(std::sin(turned));
            c.fwd[2] = c.right[0] = float(std::cos(turned));
            c.right[2] = -float(std::sin(turned));
            c.up[1] = 1;
            if (i % 2) hooks::on_reflex_marker(1, index);  // the render thread can be faster than the game's
            camera::on_constants(c);
            hooks::on_reflex_marker(1, index);
            int64_t x, y, t;
            camera::FrameCam seen;
            REQUIRE(hooks::frame_ref(index, x, y, t) && camera::find(true, index, seen) == 2);
            // The camera's entry has the counts it really turned by.
            if (i >= 150) wrong += x != now || std::fabs(double(seen.input_x) - (double(now) - left)) > 0.51;
        }
        return wrong;
    };
    g_settings = Settings{};
    g_settings.sens_auto = false;  // no time passes between these frames to measure it
    g_settings.sens_yaw = 0.05f;
    REQUIRE(play(false) == 0 && !hooks::end_reads());
    REQUIRE(play(true) == 0 && hooks::end_reads());
    // Both reads are right for a game that is done with its messages by then. Nothing to change.
    REQUIRE(play(false) == 0);
    // A game that leaves a quarter of each turn for the next frame.
    for (int i = 0; i < 3; ++i) play(false, 0.25);
    REQUIRE(play(false, 0.25) == 0);
    hooks::use_end_reads(false);
    // A game that looks down to half a radian and no further. The camera goes there with the mouse and still turns
    // sideways when the hand goes on.
    {
        double up = 0;
        int64_t before_y;
        g_input.read_consumed(before, before_y);
        g_settings.sens_pitch = 0.05f;
        const auto look = [&](int frames, int dy, bool menu) {
            for (int i = 0; i < frames; ++i, ++index) {
                m.lLastX = 20;
                m.lLastY = dy;
                bytes = sizeof(out);
                on_get_raw_input_data(reinterpret_cast<HRAWINPUT>(store_packet(packet, qpc_now())), RID_INPUT, &out, &bytes, sizeof(RAWINPUTHEADER));
                hooks::on_reflex_marker(0, index);
                int64_t x, y;
                g_input.read_consumed(x, y);
                if (!menu) {
                    turned += double(x - before) * 0.05 / 57.29577951308232;
                    up = std::max(-0.5, up - double(y - before_y) * 0.05 / 57.29577951308232);
                }
                before = x;
                before_y = y;
                camera::FrameCam c;
                c.has_index = c.orientation_ok = true;
                c.index = index;
                c.vfov = 0.9f;
                c.aspect = 1.6f;
                c.qpc = qpc_now();
                c.pitch = float(up);
                c.fwd[0] = float(std::cos(up) * std::sin(turned));
                c.fwd[1] = float(std::sin(up));
                c.fwd[2] = float(std::cos(up) * std::cos(turned));
                c.right[0] = float(std::cos(turned));
                c.right[2] = -float(std::sin(turned));
                c.up[0] = -float(std::sin(up) * std::sin(turned));
                c.up[1] = float(std::cos(up));
                c.up[2] = -float(std::sin(up) * std::cos(turned));
                camera::on_constants(c);
                hooks::on_reflex_marker(1, index);
            }
        };
        float low, high;
        look(40, 0, false);
        look(10, 16, false);
        look(10, 16, true);  // a menu opens: the camera stands still while the hand goes on
        camera::look_limits(low, high);
        REQUIRE(low < -1.5f && high > 1.5f && up > -0.2);
        look(40, 0, false);
        look(60, 16, false);
        camera::look_limits(low, high);
        REQUIRE(up == -0.5 && std::fabs(low + 0.5f) < 0.001f && high > 1.5f);

        // Draw Ahead: 10 counts a millisecond for 10 ms, a thousandth of a radian each.
        const auto lead = [&](double angle, double speed) {
            const auto now = qpc_now();
            g_ahead.share = 0.5f;
            g_ahead.reach = qpc_freq() / 50;
            g_ahead.able = now;
            g_ahead.follows = g_ahead.trust_y = true;
            g_ahead.pitch = -0.001f;
            g_ahead.looks(float(angle), before_y - 7);  // drawn seven counts ago
            mouse.hand = {};
            mouse.hand.y.speed = speed;
            mouse.hand.interval = 0.001;
            mouse.hand.t = now;
            return lead_target(now, before_y).y;
        };
        g_ahead.vertical = false;
        REQUIRE(lead(0, 10000) == 0);
        g_ahead.vertical = true;
        REQUIRE(lead(0, 10000) == 100 && lead(0, -10000) == -100);
        // At -0.407 with those seven counts, 0.0895 is left to the limit less its margin: 89 or 90 counts.
        REQUIRE(std::abs(lead(-0.4, 10000) - 89) <= 1);
        REQUIRE(lead(-0.5, 10000) == 0 && lead(-0.6, 10000) == 0);  // never the other way
        REQUIRE(lead(-0.5, -10000) == -100);
        REQUIRE(lead(NAN, 10000) == 0);
        g_ahead.vertical = g_ahead.follows = g_ahead.trust_y = false;
        g_ahead.share = 0;
        g_ahead.pitch = 0;
        g_ahead.reach = g_ahead.able = 0;
        g_ahead.looks(NAN, 0);
        mouse.hand = {};
    }
    g_settings = Settings{};
    restore_mouse();
    mouse.enabled = false;
    mouse.window = nullptr;
    register_devices = nullptr;
    std::puts("Input order OK: a game that reads the mouse after its simulation marker is found and gets that read, one that reads it before keeps its own, one that eases its camera gets the counts it turned by. Draw Ahead stops at the angle the game looks down to");
    return 0;
}
