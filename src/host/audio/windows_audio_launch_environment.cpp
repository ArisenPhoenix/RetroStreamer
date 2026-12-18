#include "host/audio/audio_launch_environment.hpp"

namespace archstreamer {

ProcessEnvironment audio_launch_environment(
    bool /*stream_media*/,
    bool /*stream_audio*/,
    bool /*host_plays_locally*/,
    const AudioTap& /*audio*/) {
    return {};
}

} // namespace archstreamer
