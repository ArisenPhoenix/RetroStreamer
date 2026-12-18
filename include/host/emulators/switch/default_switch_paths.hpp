#pragma once

#if defined(_WIN32)
#include "host/emulators/switch/windows_switch_paths.hpp"
#else
#include "host/emulators/switch/posix_switch_paths.hpp"
#endif

namespace archstreamer {

#if defined(_WIN32)
using SwitchPaths = WindowsSwitchPaths;
#else
using SwitchPaths = PosixSwitchPaths;
#endif

} // namespace archstreamer
