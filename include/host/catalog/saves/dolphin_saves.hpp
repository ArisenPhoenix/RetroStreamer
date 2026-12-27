#pragma once

#include "host/catalog/save_entry.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace archstreamer {
class GameMetaStore;
}

/** What the GameCube and the Wii saves share: both are kept by Dolphin. */
namespace archstreamer::saves {

/**
 * Where Dolphin may have put a user's saves, the folder it uses now first. A save in
 * the older one is only that game's save if the first has none.
 */
std::vector<std::filesystem::path> dolphin_user_folders(const std::filesystem::path& user_dir);

/** Catalog (system key, display name) for a disc's code or the name inside its save. */
std::optional<std::pair<std::string, std::string>> resolve_dolphin_title(
    std::string_view system_key,
    std::string_view game_code,
    std::string_view save_label,
    const SaveNameHints& hints,
    GameMetaStore* meta);

} // namespace archstreamer::saves
