#pragma once

#include "host/contracts/launch.hpp"

namespace archstreamer {

/** Child environment that pins an emulator to its present surface (empty on Windows). */
ProcessEnvironment capture_launch_environment(const PresentTarget& present);

// Remove /tmp/archstreamer-xdg-<pid> left by capture_launch_environment (no-op on Windows).
void cleanup_x11_capture_runtime_dir();

} // namespace archstreamer
