#pragma once

#include "host/contracts/launch.hpp"

namespace archstreamer {

// Composition order: audio → input → gpu → capture → emulator profile.
ProcessEnvironment build_emulator_launch_environment(const EmulatorLaunchEnvRequest& request);

} // namespace archstreamer
