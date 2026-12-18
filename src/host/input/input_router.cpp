#include "host/input/input_router.hpp"

#include "common/protocol.hpp"

#include <iostream>
#include <utility>

namespace archstreamer {

InputRouter::InputRouter(VirtualGamepadBus& gamepads, VirtualKeyboard* keyboard)
    : gamepads_(gamepads), keyboard_(keyboard), control_plane_(keyboard) {
}

void InputRouter::set_seat_assignment(SeatAssignment assignment) {
    std::lock_guard lock(mutex_);
    assignment_ = std::move(assignment);
    last_input_timestamp_by_player_.clear();
    last_touch_timestamp_by_player_.clear();
}

void InputRouter::set_udp_session_tokens(std::vector<ClientInfo> clients) {
    std::lock_guard lock(mutex_);
    udp_session_tokens_.clear();
    for (const auto& client : clients) {
        if (client.client_id != HostClientId && client.udp_session_token != 0) {
            udp_session_tokens_[client.client_id] = client.udp_session_token;
        }
    }
}

void InputRouter::set_touchscreen(std::shared_ptr<VirtualTouchscreen> touchscreen) {
    std::lock_guard lock(mutex_);
    touchscreen_ = std::move(touchscreen);
    touching_.reset();
}

void InputRouter::set_emulator_backend(EmulatorControlBackend backend) {
    std::lock_guard lock(mutex_);
    control_plane_.set_backend(backend);
}

bool InputRouter::client_has_seat(ClientId client_id) const {
    for (const auto& seat : assignment_.seats) {
        if (seat.client_id == client_id) {
            return true;
        }
    }
    return false;
}

bool InputRouter::input_token_valid(ClientId client_id, std::uint64_t token) const {
    if (client_id == HostClientId || udp_session_tokens_.empty()) {
        return true;
    }
    const auto it = udp_session_tokens_.find(client_id);
    return it != udp_session_tokens_.end() && it->second == token;
}

bool InputRouter::route(const ControllerInput& input) {
    std::lock_guard lock(mutex_);
    if (!input_token_valid(input.client_id, input.udp_session_token)) {
        return false;
    }
    const auto port = find_retroarch_port(assignment_, input.client_id, input.local_player);
    if (!port.has_value()) {
        return false;
    }

    const PlayerKey key{input.client_id, input.local_player};
    const auto last_timestamp = last_input_timestamp_by_player_.find(key);
    // Strictly older timestamps are late/reordered UDP; equal timestamps are allowed so
    // clients can send duplicate datagrams for loss recovery.
    if (last_timestamp != last_input_timestamp_by_player_.end() &&
        input.state.timestamp_us < last_timestamp->second) {
        return false;
    }

    last_input_timestamp_by_player_[key] = input.state.timestamp_us;
    gamepads_.update(*port, input.state);
    if (!first_input_logged_) {
        first_input_logged_ = true;
        std::cout
            << "First controller input applied: client " << static_cast<int>(input.client_id)
            << " local P" << static_cast<int>(input.local_player) + 1
            << " -> RetroArch P" << static_cast<int>(*port) + 1
            << " buttons=0x" << std::hex << input.state.buttons << std::dec << '\n';
    }
    if (!first_nonzero_input_logged_ &&
        (input.state.buttons != 0 || input.state.left_trigger != 0 ||
         input.state.right_trigger != 0 || input.state.left_x != 0 || input.state.left_y != 0 ||
         input.state.right_x != 0 || input.state.right_y != 0)) {
        first_nonzero_input_logged_ = true;
        std::cout
            << "First non-zero controller state applied: client "
            << static_cast<int>(input.client_id)
            << " buttons=0x" << std::hex << input.state.buttons << std::dec
            << " triggers=" << input.state.left_trigger << "/" << input.state.right_trigger
            << '\n';
    }
    return true;
}

bool InputRouter::route(const KeyboardInput& input) {
    std::lock_guard lock(mutex_);
    if (keyboard_ == nullptr) {
        return false;
    }
    if (!input_token_valid(input.client_id, input.udp_session_token)) {
        return false;
    }
    // Fast-forward / pause / menu are session-wide. Viewers have no pad seat, so do
    // not require client_has_seat() — that made remoted keyboard a no-op for Viewer
    // joins (and any client briefly without a seat map).

    const auto last_timestamp = last_keyboard_timestamp_by_client_.find(input.client_id);
    if (last_timestamp != last_keyboard_timestamp_by_client_.end() &&
        input.state.timestamp_us < last_timestamp->second) {
        return false;
    }
    last_keyboard_timestamp_by_client_[input.client_id] = input.state.timestamp_us;
    last_keyboard_client_ = input.client_id;
    keyboard_->apply(input.state);
    if (!first_keyboard_logged_) {
        first_keyboard_logged_ = true;
        std::cout
            << "First keyboard input applied: client " << static_cast<int>(input.client_id)
            << " keys=0x" << std::hex << input.state.keys << std::dec << '\n';
    }
    if (!first_nonzero_keyboard_logged_ && input.state.keys != 0) {
        first_nonzero_keyboard_logged_ = true;
        std::cout
            << "First non-zero keyboard keys from client "
            << static_cast<int>(input.client_id)
            << ": 0x" << std::hex << input.state.keys << std::dec
            << " (space=0x1 … f1=0x200 p=0x400)\n";
    }
    return true;
}

bool InputRouter::route(const TouchInput& input) {
    std::lock_guard touch_lock(touch_mutex_);
    // Shared, so unplugging it on another thread cannot pull it away mid-touch.
    std::shared_ptr<VirtualTouchscreen> touchscreen;
    {
        std::lock_guard lock(mutex_);
        if (touchscreen_ == nullptr) {
            return false;
        }
        if (!input_token_valid(input.client_id, input.udp_session_token)) {
            return false;
        }
        const auto port = find_retroarch_port(assignment_, input.client_id, input.local_player);
        if (!port.has_value()) {
            return false;
        }

        const PlayerKey key{input.client_id, input.local_player};
        const auto last_timestamp = last_touch_timestamp_by_player_.find(key);
        if (last_timestamp != last_touch_timestamp_by_player_.end() &&
            input.timestamp_us < last_timestamp->second) {
            return false;
        }
        last_touch_timestamp_by_player_[key] = input.timestamp_us;
        touchscreen = touchscreen_;
        if (input.pressed) {
            touching_ = key;
        } else {
            touching_.reset();
        }
        if (!first_touch_logged_) {
            first_touch_logged_ = true;
            std::cout
                << "First touch input: client " << static_cast<int>(input.client_id)
                << " (" << input.x << "," << input.y
                << ") pressed=" << (input.pressed ? 1 : 0) << '\n';
        }
    }
    return input.pressed ? touchscreen->touch(input.x, input.y) : touchscreen->release();
}

void InputRouter::apply_emulator_control(const EmulatorControl& control) {
    std::lock_guard lock(mutex_);
    if (keyboard_ == nullptr) {
        return;
    }
    if (!client_has_seat(control.client_id) && control.client_id != HostClientId) {
        return;
    }
    control_plane_.apply_from_client(control);
}

void InputRouter::neutralize_client(ClientId client_id) {
    std::unique_lock lock(mutex_);
    for (const auto& seat : assignment_.seats) {
        if (seat.client_id != client_id) {
            continue;
        }

        auto neutral = ControllerState{};
        const PlayerKey key{seat.client_id, seat.local_player};
        const auto last_timestamp = last_input_timestamp_by_player_.find(key);
        if (last_timestamp != last_input_timestamp_by_player_.end()) {
            neutral.timestamp_us = last_timestamp->second + 1;
            last_timestamp->second = neutral.timestamp_us;
        }
        gamepads_.update(seat.retroarch_port, neutral);
    }

    if (keyboard_ != nullptr && last_keyboard_client_.has_value() &&
        *last_keyboard_client_ == client_id) {
        keyboard_->release_all();
        last_keyboard_client_.reset();
    }
    lock.unlock();
    lift_touch_of(client_id);
}

void InputRouter::lift_touch_of(ClientId client_id) {
    std::lock_guard touch_lock(touch_mutex_);
    std::shared_ptr<VirtualTouchscreen> touchscreen;
    {
        std::lock_guard lock(mutex_);
        if (touchscreen_ == nullptr || !touching_.has_value() || touching_->client_id != client_id) {
            return;
        }
        // Same as for buttons: a late copy of the last packet must not press again.
        ++last_touch_timestamp_by_player_[*touching_];
        touching_.reset();
        touchscreen = touchscreen_;
    }
    touchscreen->release();
}

bool InputRouter::PlayerKey::operator<(const PlayerKey& other) const {
    if (client_id != other.client_id) {
        return client_id < other.client_id;
    }

    return local_player < other.local_player;
}

} // namespace archstreamer
