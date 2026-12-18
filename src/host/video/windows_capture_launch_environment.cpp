#include "host/video/capture_launch_environment.hpp"

namespace archstreamer {

void cleanup_x11_capture_runtime_dir() {}

ProcessEnvironment capture_launch_environment(const PresentTarget& /*present*/) {
    return {};
}

} // namespace archstreamer
