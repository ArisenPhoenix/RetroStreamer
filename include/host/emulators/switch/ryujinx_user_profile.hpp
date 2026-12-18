#pragma once

#include "host/emulators/save_profile.hpp"
#include "host/emulators/standalone_emulator.hpp"

#include <filesystem>
#include <string_view>

namespace archstreamer {

class RyujinxUserProfileService {
public:
    static RyujinxUserProfile prepare(
        const SaveProfile& save_profile,
        bool enable_ldn_mitm = true,
        int resolution_scale = 1,
        bool docked_mode = true,
        std::string_view profile_display_name = {},
        std::string_view lan_interface_id = {},
        std::string_view game_id = {},
        std::string_view content_stem = {},
        std::string_view title_id = {},
        const std::filesystem::path& texture_pack = {});
};

} // namespace archstreamer
