#pragma once

#include "host/emulators/standalone_emulator.hpp"

#include <string>
#include <utility>
#include <vector>

namespace archstreamer {

class RyujinxLaunchEnv {
public:
    static std::vector<std::pair<std::string, std::string>> launch_environment(
        const RyujinxUserProfile& profile);
};

} // namespace archstreamer
