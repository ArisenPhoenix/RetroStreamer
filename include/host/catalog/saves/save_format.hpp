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

/** Internals of the save browser. Callers use host/catalog/save_manager.hpp. */
namespace archstreamer::saves {

/**
 * One way saves are stored on disk. To support another, add a file that defines
 * one of these and list it in save_manager.cpp.
 */
struct SaveFormat {
    /** What its game keys start with, before the colon. */
    std::string_view kind;
    /** Add one user's saves to `out`. `meta` is null when the database is unavailable. */
    void (*list)(
        std::vector<SaveGameEntry>& out,
        const std::string& username,
        const std::filesystem::path& user_dir,
        const SaveNameHints& hints,
        GameMetaStore* meta);
    /** Delete one game; `rest` is its key after the colon. Throws if that is malformed. */
    void (*delete_game)(
        const std::string& username,
        const std::filesystem::path& user_dir,
        const std::string& rest);
    /**
     * Optional: remove what is left once every listed game of the system named like
     * `kind` has been deleted.
     */
    void (*clear_system)(
        const std::string& username,
        const std::filesystem::path& user_dir) = nullptr;
    /** Optional: teach the metadata store title ids found under any user, before listing. */
    void (*learn_titles)(const std::filesystem::path& save_root) = nullptr;
};

extern const SaveFormat kSwitchSaves;
extern const SaveFormat kPs2Saves;
extern const SaveFormat kGameCubeSaves;
extern const SaveFormat kWiiSaves;
/** RetroArch and melonDS: save files named after the game, grouped by emulator folder. */
extern const SaveFormat kFileSaves;

// Shared by the formats.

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
