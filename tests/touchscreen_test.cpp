// Links only archstreamer_emulators. The router is tested with a touchscreen that
// has nothing to do with the DS, so a new system can plug in without changes there.
#include "fake_melonds.hpp"
#include "host/emulators/nds/melonds_touchscreen.hpp"
#include "host/input/input_router.hpp"

#include <atomic>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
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

void test_leaving_lifts_the_stylus() {
    NoPads pads;
    InputRouter router(pads);
    router.set_seat_assignment(SeatAssignment{{PlayerSeat{1, 0, 0}, PlayerSeat{2, 0, 1}}});
    router.set_udp_session_tokens({ClientInfo{1, 42, "first"}, ClientInfo{2, 42, "second"}});
    const auto screen = std::make_shared<RecordingTouchscreen>();
    router.set_touchscreen(screen);
    const auto expect = [&](std::vector<std::string> log, const std::string& what) {
        check(screen->log == log, what);
        screen->log.clear();
    };

    const auto last = touch_at(42, 10, 5, true);
    router.route(last);
    router.neutralize_client(1);
    expect({"5,7", "up"}, "leaving while touching lifts the stylus");
    check(!router.route(last), "a late copy of the last touch does not press again");
    router.neutralize_client(1);
    expect({}, "a lifted stylus is not lifted twice");
    check(router.route(touch_at(42, 20, 6, true)), "a returning player can touch again");
    router.route(touch_at(42, 30, 6, false));
    router.neutralize_client(1);
    expect({"6,7", "up"}, "leaving after lifting sends nothing more");

    auto second = touch_at(42, 40, 9, true);
    second.client_id = 2;
    router.route(second);
    router.neutralize_client(1);
    expect({"9,7"}, "leaving does not lift another player's stylus");
}

/** Fails when two threads use it at once, as they may not share one connection. */
class OneAtATimeTouchscreen : public VirtualTouchscreen {
public:
    bool touch(std::uint16_t, std::uint16_t) override { return use(true); }
    bool release() override { return use(false); }
    std::atomic<bool> busy{false};
    std::atomic<bool> overlapped{false};
    std::atomic<bool> down{false};

private:
    bool use(bool pressed) {
        if (busy.exchange(true)) {
            overlapped = true;
        }
        std::this_thread::yield();
        down = pressed;
        busy = false;
        return true;
    }
};

void test_leaving_during_touches() {
    NoPads pads;
    InputRouter router(pads);
    router.set_seat_assignment(SeatAssignment{{PlayerSeat{1, 0, 0}}});
    router.set_udp_session_tokens({ClientInfo{1, 42, "player"}});
    const auto screen = std::make_shared<OneAtATimeTouchscreen>();
    router.set_touchscreen(screen);
    std::atomic<bool> done{false};
    std::thread touches([&] {
        for (std::uint64_t time = 1; time <= 50000; ++time) {
            router.route(touch_at(42, time * 10, 5, true));
        }
        done = true;
    });
    while (!done) {
        router.neutralize_client(1);
    }
    touches.join();
    router.neutralize_client(1);
    check(!screen->overlapped, "touches and leaving never reach the emulator at once");
    check(!screen->down, "the stylus ends up lifted");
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
    test_leaving_lifts_the_stylus();
    test_leaving_during_touches();
    test_melonds_touchscreen();
    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "touchscreen: ok\n";
    return 0;
}
