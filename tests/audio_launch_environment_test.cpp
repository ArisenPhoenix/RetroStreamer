// Links only archstreamer_audio, so it also proves that library stands alone.
#include "host/audio/audio_launch_environment.hpp"
#include "host/audio/streaming_audio_sink.hpp"

#include <cstdlib>
#include <iostream>
#include <string>

using namespace archstreamer;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

std::string env_value(const ProcessEnvironment& env, const std::string& key) {
    for (const auto& [name, value] : env.entries) {
        if (name == key) {
            return value;
        }
    }
    return {};
}

ProcessEnvironment stream_env(const std::string& source) {
    return audio_launch_environment(
        /*stream_media=*/true,
        /*stream_audio=*/true,
        /*host_plays_locally=*/false,
        AudioTap{AudioCaptureBackend::Pulse, source});
}

void test_slots_stay_apart() {
    const auto first = stream_env(StreamingAudioSink::slot_sink_name(0) + ".monitor");
    const auto second = stream_env(StreamingAudioSink::slot_sink_name(1) + ".monitor");
    check(env_value(first, "PULSE_SINK") == "archstreamer-0" &&
              env_value(second, "PULSE_SINK") == "archstreamer-1",
          "each slot's emulator plays into its own sink");
    check(env_value(first, "PULSE_PROP").find(
              "application.id=" + StreamingAudioSink::slot_application_id(0) + " ") !=
              std::string::npos,
          "the emulator is tagged with its slot");
    check(env_value(first, "PULSE_PROP") != env_value(second, "PULSE_PROP"),
          "slots do not share a tag");
}

void test_other_sources() {
    const auto device = stream_env("alsa_output.speakers.monitor");
    check(env_value(device, "PULSE_SINK") == "alsa_output.speakers" &&
              env_value(device, "PULSE_PROP").empty(),
          "a real device is not tagged as a slot");
    check(env_value(stream_env("alsa_input.microphone"), "PULSE_SINK").empty(),
          "a source that is not a monitor does not redirect playback");

    const auto off = audio_launch_environment(false, false, false, AudioTap{});
    check(off.entries.empty() && off.unset.empty(), "no streaming leaves audio alone");
}

} // namespace

int main() {
    ::setenv("XDG_RUNTIME_DIR", "/run/user/test", 1);
    check(env_value(stream_env(""), "PIPEWIRE_RUNTIME_DIR") == "/run/user/test",
          "PipeWire stays on the user's session");
    test_slots_stay_apart();
    test_other_sources();
    if (failures == 0) {
        std::cout << "audio launch environment: ok\n";
    }
    return failures == 0 ? 0 : 1;
}
