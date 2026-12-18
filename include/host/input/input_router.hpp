#pragma once

#include "common/protocol.hpp"
#include "host/contracts/client_info.hpp"
#include "host/input/emulator_control_plane.hpp"
#include "host/input/seat_manager.hpp"
#include "host/input/virtual_gamepad.hpp"
#include "host/input/virtual_keyboard.hpp"
#include "host/input/virtual_touchscreen.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

namespace archstreamer {

class InputRouter {
public:
    InputRouter(VirtualGamepadBus& gamepads, VirtualKeyboard* keyboard = nullptr);

    void set_seat_assignment(SeatAssignment assignment);
    void set_udp_session_tokens(std::vector<ClientInfo> clients);
    /** Plug in the session's touchscreen; null for systems without touch. */
    void set_touchscreen(std::shared_ptr<VirtualTouchscreen> touchscreen);
    /** Which backend applies EmulatorControl intents (also sets Switch-style hotkeys). */
    void set_emulator_backend(EmulatorControlBackend backend);
    bool route(const ControllerInput& input);
    bool route(const KeyboardInput& input);
    bool route(const TouchInput& input);
    void apply_emulator_control(const EmulatorControl& control);
    /** A client is gone: let go of every button, key and touch it still held. */
    void neutralize_client(ClientId client_id);

private:
    struct PlayerKey {
        ClientId client_id = 0;
        LocalPlayerIndex local_player = 0;

        bool operator<(const PlayerKey& other) const;
    };

    bool client_has_seat(ClientId client_id) const;
    bool input_token_valid(ClientId client_id, std::uint64_t token) const;
    void lift_touch_of(ClientId client_id);

    VirtualGamepadBus& gamepads_;
    VirtualKeyboard* keyboard_ = nullptr;
    EmulatorControlPlane control_plane_;
    std::shared_ptr<VirtualTouchscreen> touchscreen_;
    SeatAssignment assignment_;
    std::map<ClientId, std::uint64_t> udp_session_tokens_;
    std::map<PlayerKey, std::uint64_t> last_input_timestamp_by_player_;
    std::map<ClientId, std::uint64_t> last_keyboard_timestamp_by_client_;
    std::map<PlayerKey, std::uint64_t> last_touch_timestamp_by_player_;
    std::optional<ClientId> last_keyboard_client_;
    /** Player whose stylus is down right now. */
    std::optional<PlayerKey> touching_;
    bool first_input_logged_ = false;
    bool first_nonzero_input_logged_ = false;
    bool first_keyboard_logged_ = false;
    bool first_nonzero_keyboard_logged_ = false;
    bool first_touch_logged_ = false;
    /**
     * One touchscreen call at a time, in order. Separate from mutex_ so a slow
     * emulator never holds up buttons. Lock it before mutex_, never after.
     */
    std::mutex touch_mutex_;
    mutable std::mutex mutex_;
};

} // namespace archstreamer
