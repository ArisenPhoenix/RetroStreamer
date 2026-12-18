// Links only archstreamer_emulators. The router is tested with a touchscreen that
// has nothing to do with the DS, so a new system can plug in without changes there.
#include "fake_melonds.hpp"
#include "host/emulators/nds/melonds_touchscreen.hpp"
#include "host/input/input_router.hpp"

#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <unistd.h>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

class NoPads : public VirtualGamepadBus {
public:
    void plug(RetroArchPort) override {}
    void unplug(RetroArchPort) override {}
    void update(RetroArchPort, const ControllerState&) override {}
};

class RecordingTouchscreen : public VirtualTouchscreen {
public:
    bool touch(std::uint16_t x, std::uint16_t y) override {
        log.push_back(std::to_string(x) + "," + std::to_string(y));
        return true;
    }
    bool release() override {
        log.push_back("up");
        return true;
    }
    std::vector<std::string> log;
};

TouchInput touch_at(std::uint64_t token, std::uint64_t time, std::uint16_t x, bool pressed) {
    TouchInput input{};
    input.client_id = 1;
    input.udp_session_token = token;
    input.timestamp_us = time;
    input.x = x;
    input.y = 7;
    input.pressed = pressed;
    return input;
}

void test_router_drives_any_touchscreen() {
    NoPads pads;
    InputRouter router(pads);
    router.set_seat_assignment(SeatAssignment{{PlayerSeat{1, 0, 0}}});
    router.set_udp_session_tokens({ClientInfo{1, 42, "player"}});
    check(!router.route(touch_at(42, 1, 5, true)), "a session without touch refuses it");

    const auto screen = std::make_shared<RecordingTouchscreen>();
    router.set_touchscreen(screen);
    check(router.route(touch_at(42, 10, 65535, true)), "touch reaches the touchscreen");
    check(router.route(touch_at(42, 20, 0, false)), "lifting reaches the touchscreen");
    check(!router.route(touch_at(43, 30, 5, true)), "a wrong token is refused");
    check(!router.route(touch_at(42, 15, 5, true)), "an outdated touch is refused");
    check(screen->log == std::vector<std::string>{"65535,7", "up"},
          "positions arrive unchanged and nothing refused gets through");
    check(!screen->screen_layout().has_value(), "a touchscreen need not report its area");

    router.set_touchscreen(nullptr);
    check(!router.route(touch_at(42, 40, 5, true)), "an unplugged touchscreen gets nothing");
    check(screen.use_count() == 1, "unplugging lets go of the touchscreen");
}

void test_melonds_touchscreen() {
    const auto name = "archstreamer-touch-test-" + std::to_string(::getpid());
    {
        FakeMelonDs emulator(name);
        {
            // Reading the layout uses its own connection, and the stand-in serves
            // one at a time, so do it before the touch connection opens.
            MelonDsTouchscreen screen(name);
            const auto layout = screen.screen_layout();
            check(layout.has_value() && layout->has_bot && layout->bot_y == 192,
                  "melonDS reports its touch area");
            check(screen.touch(0, 0) && emulator.receives("TOUCH 0 0"), "top left corner");
            check(screen.touch(65535, 65535) && emulator.receives("TOUCH 255 191"),
                  "bottom right corner");
            check(screen.release() && emulator.receives("TOUCH_END"), "stylus is lifted");
        }
    }
    MelonDsTouchscreen gone(name);
    check(!gone.screen_layout().has_value(), "a closed melonDS reports no touch area");
    check(!gone.touch(1, 1), "a closed melonDS refuses touch");
}

} // namespace

int main() {
    test_router_drives_any_touchscreen();
    test_melonds_touchscreen();
    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "touchscreen: ok\n";
    return 0;
}
