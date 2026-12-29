#include "client/sdl2_controller_backend.hpp"

#include "common/controller_normalization.hpp"
#include "common/time.hpp"

#include <SDL.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <string>
#include <utility>

namespace archstreamer {
namespace {

constexpr std::uint16_t ArchStreamerVirtualVendorId = 0x1209;
constexpr std::uint16_t ArchStreamerVirtualProductIdBase = 0xa517;
constexpr auto kReopenBackoff = std::chrono::milliseconds(400);
// Brief GetAttached glitches (flaky USB after hotplug, Windows re-enumeration) used to
// close the pad and flood neutrals — that releases every button/stick and feels like the
// game "undoes" the last action about once a second. Require sustained detach first.
constexpr auto kDetachConfirm = std::chrono::milliseconds(250);
// After a successful reclaim, ignore detach blips while HID finishes coming back.
constexpr auto kAttachSettle = std::chrono::milliseconds(400);

int parse_device_index(const std::string& id) {
    int value = 0;
    const auto* begin = id.data();
    const auto* end = id.data() + id.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value);
    if (ec != std::errc{} || ptr != end || value < 0) {
        throw std::runtime_error("invalid SDL2 controller device id");
    }

    return value;
}

void set_button(
    SDL_GameController* controller,
    SDL_GameControllerButton sdl_button,
    ControllerButton button,
    std::uint32_t& buttons) {
    if (SDL_GameControllerGetButton(controller, sdl_button) != 0) {
        buttons |= button;
    }
}

bool is_archstreamer_virtual_device(const ControllerDevice& device) {
    if (device.name.rfind("ArchStreamer", 0) == 0) {
        return true;
    }

    return device.vendor_id == ArchStreamerVirtualVendorId &&
        device.product_id >= ArchStreamerVirtualProductIdBase &&
        device.product_id < ArchStreamerVirtualProductIdBase + MaxRetroArchPorts;
}

ControllerDevice device_at_index(int index) {
    const char* name = SDL_GameControllerNameForIndex(index);
    const char* path = SDL_JoystickPathForIndex(index);
    SDL_JoystickGUID guid = SDL_JoystickGetDeviceGUID(index);
    char guid_text[33] = {};
    SDL_JoystickGetGUIDString(guid, guid_text, sizeof(guid_text));

    char* mapping = SDL_GameControllerMappingForDeviceIndex(index);
    auto device = ControllerDevice{
        std::to_string(index),
        name != nullptr ? name : "Unknown controller",
        guid_text,
        path != nullptr ? path : "",
        mapping != nullptr ? mapping : "",
        SDL_JoystickGetDeviceVendor(index),
        SDL_JoystickGetDeviceProduct(index),
    };
    if (mapping != nullptr) {
        SDL_free(mapping);
    }
    return device;
}

bool index_in_use(const std::vector<std::int32_t>& used, int device_index) {
    const auto instance = static_cast<std::int32_t>(SDL_JoystickGetDeviceInstanceID(device_index));
    if (instance < 0) {
        return true;
    }
    for (const std::int32_t value : used) {
        if (value == instance) {
            return true;
        }
    }
    return false;
}

/** SDL counts its users without locking, and two threads may be scanning at once. */
std::mutex& sdl_lifetime_mutex() {
    static std::mutex mutex;
    return mutex;
}

ControllerState make_neutral_state(std::uint32_t sequence) {
    ControllerState state;
    state.sequence = sequence;
    state.timestamp_us = steady_timestamp_us();
    return state;
}

bool controller_has_activity(SDL_GameController* controller) {
    if (controller == nullptr) {
        return false;
    }
    for (int button = SDL_CONTROLLER_BUTTON_A; button < SDL_CONTROLLER_BUTTON_MAX; ++button) {
        if (SDL_GameControllerGetButton(
                controller,
                static_cast<SDL_GameControllerButton>(button)) != 0) {
            return true;
        }
    }
    const auto stick_active = [](std::int16_t value) {
        return std::abs(static_cast<int>(value)) > DefaultStickDeadzone;
    };
    if (stick_active(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX)) ||
        stick_active(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY)) ||
        stick_active(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTX)) ||
        stick_active(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTY))) {
        return true;
    }
    if (SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT) >
            DefaultTriggerDeadzone ||
        SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) >
            DefaultTriggerDeadzone) {
        return true;
    }
    return false;
}

} // namespace

struct Sdl2ControllerBackend::OpenController {
    LocalPlayerIndex local_player = 0;
    SDL_GameController* controller = nullptr;
    SDL_JoystickID instance_id = -1;
    std::string preferred_guid;
    std::string preferred_path;
    std::string preferred_name;
    std::uint16_t preferred_vendor = 0;
    std::uint16_t preferred_product = 0;
    // Last live sample — held across soft-detach so we do not emit neutrals on glitches.
    ControllerState last_good{};
    bool has_last_good = false;
    std::optional<std::chrono::steady_clock::time_point> detach_since;
    std::chrono::steady_clock::time_point attach_settle_until{};

    ~OpenController() {
        if (controller != nullptr) {
            SDL_GameControllerClose(controller);
            controller = nullptr;
        }
    }
};

struct Sdl2ControllerBackend::ControllerProbe {
    SDL_GameController* controller = nullptr;
    SDL_JoystickID instance_id = -1;
    ControllerDevice info;

    ~ControllerProbe() {
        if (controller != nullptr) SDL_GameControllerClose(controller);
    }
};

Sdl2ControllerBackend::Sdl2ControllerBackend() {
    // Without this, some Windows focus/compositor blips stop HID updates and axes snap
    // to center until the next report — same "undo every second" symptom after hotplug.
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
#if defined(__linux__)
    // SDL's own PS4 driver asks the pad for reports that some Bluetooth pads never
    // answer, and Linux waits 5 seconds each time. The kernel's driver is not affected.
    // SDL_JOYSTICK_HIDAPI_PS4=1 in the environment still brings SDL's driver back.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "0");
#elif defined(_WIN32)
    // RawInput delivers sticks and buttons as window messages, and the thread that
    // initializes SDL here does not process any: only the triggers, which SDL polls
    // through XInput, would work. Without RawInput, SDL reads the whole pad by polling.
    // SDL_JOYSTICK_RAWINPUT=1 in the environment still turns it on.
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
#endif
    std::lock_guard lock(sdl_lifetime_mutex());
    if (SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        throw std::runtime_error(SDL_GetError());
    }
    // Required for SDL_NumJoysticks / device list to update on plug/unplug.
    SDL_JoystickEventState(SDL_ENABLE);
    SDL_GameControllerEventState(SDL_ENABLE);
}

Sdl2ControllerBackend::~Sdl2ControllerBackend() {
    probes_.clear();
    opened_.clear();
    std::lock_guard lock(sdl_lifetime_mutex());
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
}

std::vector<ControllerDevice> Sdl2ControllerBackend::list_devices() const {
    SDL_PumpEvents();
    const int count = SDL_NumJoysticks();
    if (count < 0) {
        throw std::runtime_error(SDL_GetError());
    }

    std::vector<ControllerDevice> devices;
    for (int i = 0; i < count; ++i) {
        if (SDL_IsGameController(i) != SDL_TRUE) {
            continue;
        }

        auto device = device_at_index(i);
        if (is_archstreamer_virtual_device(device)) {
            continue;
        }

        devices.push_back(std::move(device));
    }

    return devices;
}

void Sdl2ControllerBackend::open_selected(const std::vector<std::string>& device_ids) {
    if (device_ids.size() > MaxPlayersPerClient) {
        throw std::runtime_error(
            "client can select at most " + std::to_string(MaxPlayersPerClient) + " controllers");
    }

    probes_.clear();
    opened_.clear();
    opened_.reserve(device_ids.size());
    SDL_PumpEvents();

    for (std::size_t i = 0; i < device_ids.size(); ++i) {
        const int index = parse_device_index(device_ids[i]);
        if (SDL_IsGameController(index) != SDL_TRUE) {
            throw std::runtime_error("selected device is not an SDL game controller");
        }

        const auto info = device_at_index(index);
        SDL_GameController* controller = SDL_GameControllerOpen(index);
        if (controller == nullptr) {
            throw std::runtime_error(SDL_GetError());
        }

        auto opened = std::make_unique<OpenController>();
        opened->local_player = static_cast<LocalPlayerIndex>(i);
        opened->controller = controller;
        if (SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
            joystick != nullptr) {
            opened->instance_id = SDL_JoystickInstanceID(joystick);
        }
        opened->preferred_guid = info.guid;
        opened->preferred_path = info.path;
        opened->preferred_name = info.name;
        opened->preferred_vendor = info.vendor_id;
        opened->preferred_product = info.product_id;
        opened->detach_since.reset();
        opened->attach_settle_until = {};
        opened_.push_back(std::move(opened));
    }

    next_reopen_attempt_ = std::chrono::steady_clock::now();
}

std::vector<std::int32_t> Sdl2ControllerBackend::used_instance_ids() const {
    std::vector<std::int32_t> used;
    used.reserve(opened_.size());
    for (const auto& opened : opened_) {
        if (opened && opened->controller != nullptr && opened->instance_id >= 0) {
            used.push_back(static_cast<std::int32_t>(opened->instance_id));
        }
    }
    return used;
}

void Sdl2ControllerBackend::push_hotplug_status(std::string message) {
    std::lock_guard lock(status_mutex_);
    pending_status_ = std::move(message);
}

std::optional<std::string> Sdl2ControllerBackend::take_hotplug_status() {
    std::lock_guard lock(status_mutex_);
    auto out = pending_status_;
    pending_status_.reset();
    return out;
}

void Sdl2ControllerBackend::close_slot(OpenController& slot, const char* reason) {
    const auto name = slot.preferred_name.empty() ? std::string("controller") : slot.preferred_name;
    if (slot.controller != nullptr) {
        SDL_GameControllerClose(slot.controller);
        slot.controller = nullptr;
    }
    slot.instance_id = -1;
    slot.detach_since.reset();
    slot.attach_settle_until = {};
    // Do not replay a pre-drop D-pad/stick after reclaim — that feels like menu "undo".
    slot.has_last_good = false;
    slot.last_good = {};
    push_hotplug_status(
        "Controller P" + std::to_string(static_cast<int>(slot.local_player) + 1) +
        " (" + name + ") " + reason +
        ". Press a button on your pad to reclaim — no host reconnect needed.");
}

bool Sdl2ControllerBackend::try_open_slot(OpenController& slot, bool scan_devices) {
    const int count = SDL_NumJoysticks();
    if (count < 0) {
        return false;
    }

    const auto used = used_instance_ids();
    auto claim_index = [&](int index, const ControllerDevice& info, const char* how) -> bool {
        if (index < 0 || index >= count || index_in_use(used, index)) {
            return false;
        }
        if (SDL_IsGameController(index) != SDL_TRUE) {
            return false;
        }
        if (is_archstreamer_virtual_device(info)) {
            return false;
        }

        SDL_GameController* controller = SDL_GameControllerOpen(index);
        if (controller == nullptr) {
            return false;
        }
        if (SDL_GameControllerGetAttached(controller) != SDL_TRUE) {
            SDL_GameControllerClose(controller);
            return false;
        }

        slot.controller = controller;
        slot.instance_id = -1;
        if (SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
            joystick != nullptr) {
            slot.instance_id = SDL_JoystickInstanceID(joystick);
        }
        // Remember whatever we claimed so the next unplug prefers this pad.
        slot.preferred_guid = info.guid;
        slot.preferred_path = info.path;
        slot.preferred_name = info.name;
        slot.preferred_vendor = info.vendor_id;
        slot.preferred_product = info.product_id;
        slot.detach_since.reset();
        slot.attach_settle_until = std::chrono::steady_clock::now() + kAttachSettle;
        slot.has_last_good = false;
        slot.last_good = {};
        push_hotplug_status(
            "Controller P" + std::to_string(static_cast<int>(slot.local_player) + 1) +
            " reconnected: " + info.name + " (" + how + ")");
        return true;
    };

    // 1) Exact match: same OS device path (USB vs BT siblings share GUID but not path).
    if (scan_devices && !slot.preferred_path.empty()) {
        for (int index = 0; index < count; ++index) {
            if (index_in_use(used, index) || SDL_IsGameController(index) != SDL_TRUE) {
                continue;
            }
            const auto info = device_at_index(index);
            if (info.path == slot.preferred_path && claim_index(index, info, "same device")) {
                return true;
            }
        }
    }

    // A changed device path can still be identified when exactly one free pad
    // matches the original controller's nonzero vendor, product and GUID.
    if (scan_devices && slot.preferred_vendor != 0 && slot.preferred_product != 0 &&
        !slot.preferred_guid.empty()) {
        const auto matching_slots = std::count_if(opened_.begin(), opened_.end(), [&](const auto& candidate) {
            return candidate && !candidate->controller &&
                candidate->preferred_vendor == slot.preferred_vendor &&
                candidate->preferred_product == slot.preferred_product &&
                candidate->preferred_guid == slot.preferred_guid;
        });
        int match = -1;
        int matches = 0;
        for (int index = 0; index < count; ++index) {
            if (index_in_use(used, index) || SDL_IsGameController(index) != SDL_TRUE) continue;
            const auto info = device_at_index(index);
            if (!is_archstreamer_virtual_device(info) && info.vendor_id == slot.preferred_vendor &&
                info.product_id == slot.preferred_product && info.guid == slot.preferred_guid) {
                match = index;
                ++matches;
            }
        }
        if (matches == 1 && matching_slots == 1 &&
            claim_index(match, device_at_index(match), "matching device")) return true;
    }

    // Keep candidates open across polls: SDL cannot reliably report input from a
    // device that is opened and immediately closed on every retry. A new press
    // can then claim a free slot even when re-pairing changes the identity.
    if (scan_devices) {
        probes_.erase(std::remove_if(probes_.begin(), probes_.end(), [&](const auto& probe) {
            return !probe || !probe->controller ||
                SDL_GameControllerGetAttached(probe->controller) != SDL_TRUE ||
                std::find(used.begin(), used.end(), probe->instance_id) != used.end();
        }), probes_.end());
        for (int index = 0; index < count; ++index) {
            if (index_in_use(used, index) || SDL_IsGameController(index) != SDL_TRUE) {
                continue;
            }
            const auto instance = SDL_JoystickGetDeviceInstanceID(index);
            if (std::any_of(probes_.begin(), probes_.end(), [&](const auto& probe) {
                    return probe->instance_id == instance;
                })) continue;
            const auto info = device_at_index(index);
            if (is_archstreamer_virtual_device(info)) {
                continue;
            }

            SDL_GameController* probe = SDL_GameControllerOpen(index);
            if (probe == nullptr) {
                continue;
            }
            if (SDL_GameControllerGetAttached(probe) != SDL_TRUE) {
                SDL_GameControllerClose(probe);
                continue;
            }
            auto candidate = std::make_unique<ControllerProbe>();
            candidate->controller = probe;
            candidate->instance_id = instance;
            candidate->info = info;
            probes_.push_back(std::move(candidate));
        }
    }

    SDL_GameControllerUpdate();
    for (auto it = probes_.begin(); it != probes_.end(); ++it) {
        auto& probe = **it;
        if (std::find(used.begin(), used.end(), probe.instance_id) != used.end() ||
            SDL_GameControllerGetAttached(probe.controller) != SDL_TRUE ||
            !controller_has_activity(probe.controller)) continue;
        const auto info = probe.info;
        slot.controller = std::exchange(probe.controller, nullptr);
        slot.instance_id = probe.instance_id;
        probes_.erase(it);
        slot.preferred_guid = info.guid;
        slot.preferred_path = info.path;
        slot.preferred_name = info.name;
        slot.preferred_vendor = info.vendor_id;
        slot.preferred_product = info.product_id;
        slot.detach_since.reset();
        slot.attach_settle_until = std::chrono::steady_clock::now() + kAttachSettle;
        slot.has_last_good = false;
        slot.last_good = {};
        push_hotplug_status(
            "Controller P" + std::to_string(static_cast<int>(slot.local_player) + 1) +
            " reconnected: " + info.name + " (input)");
        return true;
    }
    return false;
}

void Sdl2ControllerBackend::refresh_hotplug() {
    // Drain the event queue so joystick hotplug updates SDL_NumJoysticks().
    // Track REMOVED for our instance so we can start the detach debounce immediately.
    SDL_PumpEvents();
    SDL_Event event;
    while (SDL_PollEvent(&event) != 0) {
        if (event.type != SDL_CONTROLLERDEVICEREMOVED && event.type != SDL_JOYDEVICEREMOVED) {
            continue;
        }
        const SDL_JoystickID removed_id =
            event.type == SDL_CONTROLLERDEVICEREMOVED
                ? event.cdevice.which
                : event.jdevice.which;
        for (auto& opened : opened_) {
            if (!opened || opened->controller == nullptr) {
                continue;
            }
            if (opened->instance_id == removed_id) {
                const auto now = std::chrono::steady_clock::now();
                if (!opened->detach_since.has_value()) {
                    opened->detach_since = now;
                }
            }
        }
    }

    const auto now = std::chrono::steady_clock::now();
    bool need_reopen = false;
    for (auto& opened : opened_) {
        if (!opened) {
            continue;
        }
        if (opened->controller == nullptr) {
            need_reopen = true;
            continue;
        }

        const bool attached = SDL_GameControllerGetAttached(opened->controller) == SDL_TRUE;
        if (attached) {
            opened->detach_since.reset();
            continue;
        }

        // Still settling after reclaim — keep the handle; poll() holds last-good.
        if (now < opened->attach_settle_until) {
            if (!opened->detach_since.has_value()) {
                opened->detach_since = now;
            }
            continue;
        }

        if (!opened->detach_since.has_value()) {
            opened->detach_since = now;
            continue;
        }
        if (now - *opened->detach_since < kDetachConfirm) {
            continue;
        }

        close_slot(*opened, "disconnected");
        need_reopen = true;
    }

    if (!need_reopen) {
        return;
    }

    const bool scan_devices = now >= next_reopen_attempt_;
    if (scan_devices) next_reopen_attempt_ = now + kReopenBackoff;

    for (auto& opened : opened_) {
        if (!opened || opened->controller != nullptr) {
            continue;
        }
        try_open_slot(*opened, scan_devices);
    }
    if (std::none_of(opened_.begin(), opened_.end(), [](const auto& slot) {
            return slot && slot->controller == nullptr;
        })) probes_.clear();
}

std::optional<ControllerState> Sdl2ControllerBackend::poll(LocalPlayerIndex local_player) {
    refresh_hotplug();
    SDL_GameControllerUpdate();

    OpenController* slot = nullptr;
    for (auto& opened : opened_) {
        if (opened && opened->local_player == local_player) {
            slot = opened.get();
            break;
        }
    }

    if (slot == nullptr) {
        return std::nullopt;
    }

    const bool live =
        slot->controller != nullptr &&
        SDL_GameControllerGetAttached(slot->controller) == SDL_TRUE;

    // Confirmed unplug: neutrals so host uinput does not stick.
    if (slot->controller == nullptr) {
        return make_neutral_state(next_sequence_++);
    }

    // Soft-detach / settle: keep last-good (or neutral if we never had a sample)
    // instead of releasing every button for a one-frame USB glitch.
    if (!live) {
        if (slot->has_last_good) {
            auto held = slot->last_good;
            held.sequence = next_sequence_++;
            held.timestamp_us = steady_timestamp_us();
            return held;
        }
        return make_neutral_state(next_sequence_++);
    }

    SDL_GameController* controller = slot->controller;
    ControllerState state;
    state.sequence = next_sequence_++;
    state.timestamp_us = steady_timestamp_us();
    const auto left = normalize_stick(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTX),
                                      SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_LEFTY));
    const auto right = normalize_stick(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTX),
                                       SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_RIGHTY));
    state.left_x = left.x;
    state.left_y = left.y;
    state.right_x = right.x;
    state.right_y = right.y;
    state.left_trigger = normalize_trigger(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
    state.right_trigger = normalize_trigger(SDL_GameControllerGetAxis(controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));

    set_button(controller, SDL_CONTROLLER_BUTTON_A, ButtonA, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_B, ButtonB, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_X, ButtonX, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_Y, ButtonY, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_BACK, ButtonBack, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_GUIDE, ButtonGuide, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_START, ButtonStart, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_LEFTSTICK, ButtonLeftStick, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_RIGHTSTICK, ButtonRightStick, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_LEFTSHOULDER, ButtonLeftShoulder, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, ButtonRightShoulder, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_DPAD_UP, ButtonDpadUp, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_DPAD_DOWN, ButtonDpadDown, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_DPAD_LEFT, ButtonDpadLeft, state.buttons);
    set_button(controller, SDL_CONTROLLER_BUTTON_DPAD_RIGHT, ButtonDpadRight, state.buttons);

    // Some paths (virtio-evdev, odd HID adapters) expose the D-pad only as hat 0 while
    // SDL_GameControllerGetButton(DPAD_*) stays zero. Merge hat bits into the *same*
    // ButtonDpad* flags. On a normal DualShock/Xbox pad the GameController mapping
    // already covers the D-pad, so this is a no-op or a redundant OR — never a second
    // logical press for RetroArch (the host emits each bit once).
    if (SDL_Joystick* joystick = SDL_GameControllerGetJoystick(controller);
        joystick != nullptr && SDL_JoystickNumHats(joystick) > 0) {
        const Uint8 hat = SDL_JoystickGetHat(joystick, 0);
        if ((hat & SDL_HAT_UP) != 0) {
            state.buttons |= ButtonDpadUp;
        }
        if ((hat & SDL_HAT_DOWN) != 0) {
            state.buttons |= ButtonDpadDown;
        }
        if ((hat & SDL_HAT_LEFT) != 0) {
            state.buttons |= ButtonDpadLeft;
        }
        if ((hat & SDL_HAT_RIGHT) != 0) {
            state.buttons |= ButtonDpadRight;
        }
    }

    slot->last_good = state;
    slot->has_last_good = true;
    return state;
}

} // namespace archstreamer
