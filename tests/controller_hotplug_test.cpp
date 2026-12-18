#include "client/sdl2_controller_backend.hpp"

#include <SDL.h>

#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>

using namespace archstreamer;
using namespace std::chrono_literals;

int main() {
#if SDL_VERSION_ATLEAST(2, 0, 14)
    try {
        Sdl2ControllerBackend backend;
        const int p1 = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 1);
        const int p2 = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 1);
        if (p1 < 0 || p2 < 0) throw std::runtime_error(SDL_GetError());
        const auto p2_id = SDL_JoystickGetDeviceInstanceID(p2);
        backend.open_selected({std::to_string(p1), std::to_string(p2)});
        if (SDL_JoystickDetachVirtual(p1) != 0) throw std::runtime_error(SDL_GetError());
        for (int i = 0; i < 100; ++i) {
            (void)backend.poll(0);
            (void)backend.poll(1);
            std::this_thread::sleep_for(5ms);
        }
        const int replacement = SDL_JoystickAttachVirtual(SDL_JOYSTICK_TYPE_GAMECONTROLLER, 6, 15, 1);
        if (replacement < 0) throw std::runtime_error(SDL_GetError());
        SDL_Joystick* replacement_handle = SDL_JoystickOpen(replacement);
        if (!replacement_handle) throw std::runtime_error(SDL_GetError());
        // Let the backend discover an idle, pathless replacement before pressing.
        for (int i = 0; i < 120; ++i) {
            (void)backend.poll(0);
            (void)backend.poll(1);
            std::this_thread::sleep_for(5ms);
        }
        if (SDL_JoystickSetVirtualButton(replacement_handle, SDL_CONTROLLER_BUTTON_A, 1) != 0) {
            throw std::runtime_error(SDL_GetError());
        }
        bool reclaimed = false;
        // The press is shorter than the 400 ms discovery interval. An idle
        // replacement must remain open and be sampled between discovery scans.
        for (int i = 0; i < 6; ++i) {
            const auto state = backend.poll(0);
            const auto other = backend.poll(1);
            if (other && (other->buttons & ButtonA)) throw std::runtime_error("replacement stole player 2");
            if (state && (state->buttons & ButtonA)) { reclaimed = true; break; }
            std::this_thread::sleep_for(5ms);
        }
        SDL_JoystickClose(replacement_handle);
        if (!reclaimed) throw std::runtime_error("replacement input did not reclaim player 1");
        int p2_index = -1;
        for (int i = 0; i < SDL_NumJoysticks(); ++i) {
            if (SDL_JoystickGetDeviceInstanceID(i) == p2_id) p2_index = i;
        }
        if (p2_index < 0) throw std::runtime_error("player 2 disappeared");
        SDL_Joystick* p2_handle = SDL_JoystickOpen(p2_index);
        if (!p2_handle || SDL_JoystickSetVirtualButton(p2_handle, SDL_CONTROLLER_BUTTON_B, 1) != 0) {
            throw std::runtime_error(SDL_GetError());
        }
        const auto p2_state = backend.poll(1);
        SDL_JoystickClose(p2_handle);
        if (!p2_state || !(p2_state->buttons & ButtonB)) {
            throw std::runtime_error("player 2 no longer receives its controller input");
        }
#if SDL_VERSION_ATLEAST(2, 24, 0)
        // A uniquely identified pad should reclaim without a button press when
        // its OS path is unavailable or changes after re-pairing.
        Sdl2ControllerBackend identity_backend;
        SDL_VirtualJoystickDesc desc{};
        desc.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
        desc.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
        desc.naxes = 6;
        desc.nbuttons = 15;
        desc.nhats = 1;
        desc.vendor_id = 0x1234;
        desc.product_id = 0x5678;
        desc.name = "Test controller";
        const int original = SDL_JoystickAttachVirtualEx(&desc);
        if (original < 0) throw std::runtime_error(SDL_GetError());
        identity_backend.open_selected({std::to_string(original)});
        if (SDL_JoystickDetachVirtual(original) != 0) throw std::runtime_error(SDL_GetError());
        for (int i = 0; i < 100; ++i) {
            (void)identity_backend.poll(0);
            std::this_thread::sleep_for(5ms);
        }
        const int new_index = SDL_JoystickAttachVirtualEx(&desc);
        if (new_index < 0) throw std::runtime_error(SDL_GetError());
        bool automatically_reclaimed = false;
        for (int i = 0; i < 200; ++i) {
            (void)identity_backend.poll(0);
            if (const auto status = identity_backend.take_hotplug_status(); status &&
                status->find("reconnected") != std::string::npos) {
                automatically_reclaimed = true;
                break;
            }
            std::this_thread::sleep_for(5ms);
        }
        if (!automatically_reclaimed) throw std::runtime_error("matching controller did not reconnect automatically");
#endif
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
#else
    std::cout << "SDL virtual joystick support unavailable; test skipped\n";
    return 0;
#endif
}
