#include "host/video/x_display_number.hpp"

#include <filesystem>
#include <string>
#include <system_error>

namespace archstreamer {

bool x_display_number_free(int display_number) {
    if (display_number < 0) {
        return true;
    }
    const auto suffix = std::to_string(display_number);
    std::error_code error;
    if (std::filesystem::exists("/tmp/.X11-unix/X" + suffix, error)) {
        return false;
    }
    return !std::filesystem::exists("/tmp/.X" + suffix + "-lock", error);
}

} // namespace archstreamer
