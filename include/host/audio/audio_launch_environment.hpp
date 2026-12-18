#pragma once

#include "host/contracts/launch.hpp"

namespace archstreamer {

/** Child environment that routes an emulator's sound to its audio tap (empty on Windows). */
ProcessEnvironment audio_launch_environment(
    bool stream_media,
    bool stream_audio,
    bool host_plays_locally,
    const AudioTap& audio);

} // namespace archstreamer
