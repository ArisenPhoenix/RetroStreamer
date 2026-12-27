#pragma once

#include "host/catalog/save_entry.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

namespace archstreamer {
class GameMetaStore;
}

/** Shared by the save stores. Callers use host/catalog/save_manager.hpp. */
namespace archstreamer::saves {

std::string to_lower(std::string value);
std::uint64_t directory_bytes(const std::filesystem::path& path);
void remove_path_best_effort(const std::filesystem::path& path);

/** Drop the record that a user played one game, or any game of a system. */
void forget_played_game(const std::string& username, std::string_view game_id);
void forget_played_system(const std::string& username, std::string_view system_key);

/** Add games the user has played that have no save of their own yet. */
void append_meta_system_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    std::string_view system_key,
    GameMetaStore* meta,
    const std::unordered_set<std::string>& skip_catalog_ids);

} // namespace archstreamer::saves
