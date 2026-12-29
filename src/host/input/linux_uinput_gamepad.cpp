#include "host/input/linux_uinput_gamepad.hpp"
#include "host/input/linux_uinput_isolation.hpp"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace archstreamer {
namespace {

void checked_ioctl(int fd, unsigned long request, int value, const char* message) {
    if (ioctl(fd, request, value) < 0) {
        throw std::runtime_error(std::string(message) + ": " + std::strerror(errno));
    }
}

void emit_event(int fd, std::uint16_t type, std::uint16_t code, std::int32_t value) {
    input_event event{};
    event.type = type;
    event.code = code;
    event.value = value;

    if (write(fd, &event, sizeof(event)) != sizeof(event)) {
        throw std::runtime_error(std::string("failed to write uinput event: ") + std::strerror(errno));
    }
}

void setup_abs(uinput_user_dev& device, int axis, int min, int max, int flat = 0) {
    device.absmin[axis] = min;
    device.absmax[axis] = max;
    device.absflat[axis] = flat;
}

void set_button_bit(int fd, int button) {
    checked_ioctl(fd, UI_SET_KEYBIT, button, "failed to set uinput button bit");
}

void isolate_created_pad(int uinput_fd, const void* owner) {
    std::vector<std::string> nodes;
    for (int attempt = 0; attempt < 40 && nodes.empty(); ++attempt) {
        nodes = input_dev_nodes_for_uinput(uinput_fd);
        if (nodes.empty()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    for (const auto& path : nodes) {
        const int event_fd = hold_input_node_for_session(path);
        if (event_fd < 0) {
            continue;
        }
        register_isolated_pad_node(IsolatedPadNode{path, event_fd, owner});
        (void)hide_input_node_from_desktop(path);
    }
    if (nodes.empty()) {
        std::cerr << "Virtual pad: no /dev/input node to isolate after uinput create\n";
    }
}

} // namespace

LinuxUinputGamepadBus::LinuxUinputGamepadBus(VirtualGamepadIdentity identity)
    : identity_(std::move(identity)) {
    if (identity_.name.empty()) {
        identity_.name = "ArchStreamer Virtual Gamepad";
    }
}

LinuxUinputGamepadBus::LinuxUinputGamepadBus(std::vector<VirtualGamepadIdentity> identities)
    : identities_(std::move(identities)) {
    if (identities_.empty()) {
        identity_.name = "ArchStreamer Virtual Gamepad";
    }
}

LinuxUinputGamepadBus::~LinuxUinputGamepadBus() {
    for (RetroArchPort port = 0; port < pads_.size(); ++port) {
        unplug(port);
    }
}

void LinuxUinputGamepadBus::plug(RetroArchPort port) {
    auto& pad = pad_for(port);
    if (pad.plugged) {
        return;
    }

    const int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        throw std::runtime_error(std::string("failed to open /dev/uinput: ") + std::strerror(errno));
    }
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
        close(fd);
        throw std::runtime_error(std::string("failed to mark uinput fd close-on-exec: ") + std::strerror(errno));
    }

    try {
        checked_ioctl(fd, UI_SET_EVBIT, EV_KEY, "failed to enable uinput key events");
        checked_ioctl(fd, UI_SET_EVBIT, EV_ABS, "failed to enable uinput absolute axis events");

        set_button_bit(fd, BTN_SOUTH);
        set_button_bit(fd, BTN_EAST);
        set_button_bit(fd, BTN_WEST);
        set_button_bit(fd, BTN_NORTH);
        set_button_bit(fd, BTN_SELECT);
        set_button_bit(fd, BTN_MODE);
        set_button_bit(fd, BTN_START);
        set_button_bit(fd, BTN_THUMBL);
        set_button_bit(fd, BTN_THUMBR);
        set_button_bit(fd, BTN_TL);
        set_button_bit(fd, BTN_TR);
        // D-pad as buttons only. RetroArch sdl2 binds indices 11-14; ABS_HAT / h0*
        // bindings were unreliable here and dual hat+btn caused menu multi-steps.
        set_button_bit(fd, BTN_DPAD_UP);
        set_button_bit(fd, BTN_DPAD_DOWN);
        set_button_bit(fd, BTN_DPAD_LEFT);
        set_button_bit(fd, BTN_DPAD_RIGHT);

        checked_ioctl(fd, UI_SET_ABSBIT, ABS_X, "failed to set ABS_X");
        checked_ioctl(fd, UI_SET_ABSBIT, ABS_Y, "failed to set ABS_Y");
        checked_ioctl(fd, UI_SET_ABSBIT, ABS_RX, "failed to set ABS_RX");
        checked_ioctl(fd, UI_SET_ABSBIT, ABS_RY, "failed to set ABS_RY");
        checked_ioctl(fd, UI_SET_ABSBIT, ABS_Z, "failed to set ABS_Z");
        checked_ioctl(fd, UI_SET_ABSBIT, ABS_RZ, "failed to set ABS_RZ");
        ioctl(fd, UI_SET_PHYS, "archstreamer/virtual");

        const auto identity = identity_for(port);

        uinput_user_dev device{};
        std::snprintf(device.name, UINPUT_MAX_NAME_SIZE, "%s", identity.name.c_str());
        device.id.bustype = BUS_USB;
        device.id.vendor = identity.vendor_id;
        device.id.product = identity.product_id;
        device.id.version = identity.version;

        setup_abs(device, ABS_X, -32768, 32767);
        setup_abs(device, ABS_Y, -32768, 32767);
        setup_abs(device, ABS_RX, -32768, 32767);
        setup_abs(device, ABS_RY, -32768, 32767);
        setup_abs(device, ABS_Z, 0, 65535);
        setup_abs(device, ABS_RZ, 0, 65535);

        if (write(fd, &device, sizeof(device)) != sizeof(device)) {
            throw std::runtime_error(std::string("failed to configure uinput device: ") + std::strerror(errno));
        }
        checked_ioctl(fd, UI_DEV_CREATE, 0, "failed to create uinput device");

        pad.fd = fd;
        pad.plugged = true;
        isolate_created_pad(fd, this);
    } catch (...) {
        close(fd);
        throw;
    }
}

void LinuxUinputGamepadBus::unplug(RetroArchPort port) {
    auto& pad = pad_for(port);
    if (!pad.plugged) {
        return;
    }

    const auto nodes = input_dev_nodes_for_uinput(pad.fd);
    ioctl(pad.fd, UI_DEV_DESTROY);
    clear_isolated_pad_nodes_for_paths(nodes);
    close(pad.fd);
    pad.fd = -1;
    pad.plugged = false;
    pad.has_last = false;
    pad.last = {};
}

void LinuxUinputGamepadBus::update(RetroArchPort port, const ControllerState& state) {
    auto& pad = pad_for(port);
    if (!pad.plugged) {
        plug(port);
    }

    const auto& prev = pad.last;
    const bool first = !pad.has_last;
    bool dirty = first;

    const auto emit_abs_if_changed = [&](std::uint16_t code, std::int32_t value, std::int32_t previous) {
        if (first || value != previous) {
            emit_event(pad.fd, EV_ABS, code, value);
            dirty = true;
        }
    };
    const auto emit_btn_if_changed = [&](ControllerButton source, int target) {
        const bool pressed = (state.buttons & source) != 0;
        const bool was_pressed = (prev.buttons & source) != 0;
        if (first || pressed != was_pressed) {
            emit_event(pad.fd, EV_KEY, target, pressed ? 1 : 0);
            dirty = true;
        }
    };

    // ARCHSTREAMER_LOG_STICKS=1: one line per stick change, as written to the virtual pad.
    static const bool log_sticks = [] {
        const char* v = std::getenv("ARCHSTREAMER_LOG_STICKS");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    if (log_sticks && (first || state.left_x != prev.left_x || state.left_y != prev.left_y ||
                       state.right_x != prev.right_x || state.right_y != prev.right_y)) {
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::cerr << "[sticks " << ms << "ms port " << static_cast<int>(port) << "] L "
                  << state.left_x << ',' << state.left_y << "  R "
                  << state.right_x << ',' << state.right_y << '\n';
    }

    emit_abs_if_changed(ABS_X, state.left_x, prev.left_x);
    emit_abs_if_changed(ABS_Y, state.left_y, prev.left_y);
    emit_abs_if_changed(ABS_RX, state.right_x, prev.right_x);
    emit_abs_if_changed(ABS_RY, state.right_y, prev.right_y);
    emit_abs_if_changed(ABS_Z, state.left_trigger, prev.left_trigger);
    emit_abs_if_changed(ABS_RZ, state.right_trigger, prev.right_trigger);

    emit_btn_if_changed(ButtonA, BTN_SOUTH);
    emit_btn_if_changed(ButtonB, BTN_EAST);
    emit_btn_if_changed(ButtonX, BTN_WEST);
    emit_btn_if_changed(ButtonY, BTN_NORTH);
    emit_btn_if_changed(ButtonBack, BTN_SELECT);
    emit_btn_if_changed(ButtonGuide, BTN_MODE);
    emit_btn_if_changed(ButtonStart, BTN_START);
    emit_btn_if_changed(ButtonLeftStick, BTN_THUMBL);
    emit_btn_if_changed(ButtonRightStick, BTN_THUMBR);
    emit_btn_if_changed(ButtonLeftShoulder, BTN_TL);
    emit_btn_if_changed(ButtonRightShoulder, BTN_TR);
    emit_btn_if_changed(ButtonDpadUp, BTN_DPAD_UP);
    emit_btn_if_changed(ButtonDpadDown, BTN_DPAD_DOWN);
    emit_btn_if_changed(ButtonDpadLeft, BTN_DPAD_LEFT);
    emit_btn_if_changed(ButtonDpadRight, BTN_DPAD_RIGHT);

    if (dirty) {
        emit_event(pad.fd, EV_SYN, SYN_REPORT, 0);
    }
    pad.last = state;
    pad.has_last = true;
}

LinuxUinputGamepadBus::Pad& LinuxUinputGamepadBus::pad_for(RetroArchPort port) {
    if (port >= pads_.size()) {
        throw std::runtime_error("invalid RetroArch port");
    }

    return pads_[port];
}

const LinuxUinputGamepadBus::Pad& LinuxUinputGamepadBus::pad_for(RetroArchPort port) const {
    if (port >= pads_.size()) {
        throw std::runtime_error("invalid RetroArch port");
    }

    return pads_[port];
}

VirtualGamepadIdentity LinuxUinputGamepadBus::identity_for(RetroArchPort port) const {
    if (port < identities_.size()) {
        auto identity = identities_[port];
        if (identity.name.empty()) {
            identity.name = "ArchStreamer Virtual Gamepad";
        }
        identity.name += " P" + std::to_string(static_cast<int>(port) + 1);
        identity.product_id = static_cast<std::uint16_t>(identity.product_id + port);
        return identity;
    }

    auto identity = identity_;
    identity.name += " P" + std::to_string(static_cast<int>(port) + 1);
    identity.product_id = static_cast<std::uint16_t>(identity.product_id + port);
    return identity;
}

} // namespace archstreamer
