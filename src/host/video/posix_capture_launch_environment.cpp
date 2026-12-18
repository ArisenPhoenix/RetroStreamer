#include "host/video/capture_launch_environment.hpp"

#include "common/platform/paths.hpp"
#include "host/video/virtual_display.hpp"

#include <filesystem>
#include <string>
#include <system_error>

#include <unistd.h>

namespace archstreamer {
namespace {

// Private XDG_RUNTIME_DIR without Wayland sockets. Pulse uses PULSE_SERVER —
// do not symlink pulse/ here (libpulse rejects that).
std::string prepare_x11_capture_runtime_dir() {
    const auto dir =
        std::filesystem::path{"/tmp"} / ("archstreamer-xdg-" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        return {};
    }
    std::filesystem::permissions(
        dir,
        std::filesystem::perms::owner_all,
        std::filesystem::perm_options::replace,
        ec);
    return dir.string();
}

} // namespace

void cleanup_x11_capture_runtime_dir() {
    const auto dir =
        std::filesystem::path{"/tmp"} / ("archstreamer-xdg-" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

ProcessEnvironment capture_launch_environment(const PresentTarget& present) {
    ProcessEnvironment env;
    if (!present.captures()) {
        return env;
    }
    // Mutually exclusive capture backends.
    if (present.uses_pipewire()) {
        env.merge_pairs(gamescope_launch_environment());
        return env;
    }
    if (present.uses_x11_capture()) {
        // Xvfb/Xephyr/VirtualGL: pin the emulator to the capture DISPLAY and strip
        // Wayland so RetroArch/SDL/Qt cannot attach to the host compositor (visible
        // game on the host desktop + black ximagesrc for clients).
        if (!present.display.empty()) {
            env.set("DISPLAY", present.display);
        }
        env.add_unset("WAYLAND_DISPLAY");
        env.add_unset("WAYLAND_SOCKET");
        env.set("XDG_SESSION_TYPE", "x11");
        env.set("GDK_BACKEND", "x11");
        env.set("SDL_VIDEODRIVER", "x11");
        env.set("QT_QPA_PLATFORM", "xcb");
        if (const auto runtime = prepare_x11_capture_runtime_dir(); !runtime.empty()) {
            env.set("XDG_RUNTIME_DIR", runtime);
            const std::filesystem::path real_rt = user_runtime_directory();
            // Keep Pulse/PipeWire on the real session while XDG_RUNTIME_DIR stays
            // Wayland-free (private dir has no wayland-0 socket).
            env.set("PIPEWIRE_RUNTIME_DIR", real_rt.string());
            const auto pulse_native = real_rt / "pulse" / "native";
            std::error_code ec;
            if (std::filesystem::exists(pulse_native, ec) && !ec) {
                env.set("PULSE_SERVER", "unix:" + pulse_native.string());
            }
        }
        if (present.uses_virtualgl()) {
            env.merge_pairs(virtual_gl_environment(present.vgl_device));
        }
    }
    return env;
}

} // namespace archstreamer
