#include "host/contracts/launch.hpp"

#include "common/platform/process_utils.hpp"
#include "host/audio/streaming_audio_sink.hpp"
#include "host/video/virtual_display.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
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

std::filesystem::path real_xdg_runtime_dir() {
    if (const char* env_rt = std::getenv("XDG_RUNTIME_DIR");
        env_rt != nullptr && env_rt[0] != '\0') {
        return env_rt;
    }
    return std::filesystem::path{"/run/user"} / std::to_string(geteuid());
}

} // namespace

void cleanup_x11_capture_runtime_dir() {
    const auto dir =
        std::filesystem::path{"/tmp"} / ("archstreamer-xdg-" + std::to_string(getpid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

ProcessEnvironment audio_launch_environment(
    bool stream_media,
    bool stream_audio,
    bool host_plays_locally,
    const AudioTap& audio) {
    ProcessEnvironment env;
    const std::string& audio_source = audio.source;
    if (stream_media) {
        env.set("SDL_AUDIODRIVER", "pulse");
    }
    if (stream_audio) {
        // Pin Pulse/PipeWire to the real user session so SDL (melonDS under
        // gamescope) hits the same server we park/capture from.
        const auto real_rt = real_xdg_runtime_dir();
        env.set("PIPEWIRE_RUNTIME_DIR", real_rt.string());
        const auto pulse_native = real_rt / "pulse" / "native";
        std::error_code ec;
        if (std::filesystem::exists(pulse_native, ec) && !ec) {
            env.set("PULSE_SERVER", "unix:" + pulse_native.string());
        }
        if (!audio_source.empty() && audio_source.ends_with(".monitor")) {
            const auto sink = audio_source.substr(0, audio_source.size() - 8);
            env.set("PULSE_SINK", sink);
            // Tag this emulator so concurrent slots park/capture independently and
            // PipeWire stream-restore does not link both Ryujinx volumes together.
            // Use PULSE_PROP= (not PULSE_PROP_application.id): gamescope strips any
            // environment variable whose name contains a '.' before exec'ing the game.
            if (StreamingAudioSink::is_streaming_sink_name(sink)) {
                std::string app_id = sink;
                std::string app_name = "ArchStreamer";
                if (sink == StreamingAudioSink::kName) {
                    app_id = StreamingAudioSink::kName;
                } else if (sink.rfind("archstreamer-", 0) == 0) {
                    try {
                        const int slot =
                            std::stoi(sink.substr(std::string("archstreamer-").size()));
                        app_id = StreamingAudioSink::slot_application_id(slot);
                        app_name = "ArchStreamer-Slot-" + std::to_string(slot);
                    } catch (const std::exception&) {
                        app_id = sink;
                        app_name = sink;
                    }
                }
                env.set(
                    "PULSE_PROP",
                    "application.id=" + app_id + " application.name=" + app_name +
                        " module-stream-restore.id=" + app_id);
            }
        }
        // Prefer a small Pulse quantum so audio_sync pacing stays near realtime.
        env.set("PULSE_LATENCY_MSEC", "40");
    } else if (host_plays_locally) {
        // Keep Host Player on the real default sink even if a prior stream left
        // PULSE_SINK=archstreamer in the GUI process environment.
        env.set("SDL_AUDIODRIVER", "pulse");
        const auto default_sink = read_command_output("pactl get-default-sink 2>/dev/null");
        if (!default_sink.empty() && !StreamingAudioSink::is_streaming_sink_name(default_sink)) {
            env.set("PULSE_SINK", default_sink);
        }
    }
    return env;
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
            const auto real_rt = real_xdg_runtime_dir();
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
