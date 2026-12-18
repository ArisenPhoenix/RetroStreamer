#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace archstreamer {

struct SaveNameHints {
    /** Lowercased file/dir stem → (system_key, display_name). */
    std::unordered_map<std::string, std::pair<std::string, std::string>> by_stem;
};

struct SaveGameEntry {
    std::string username;
    std::string system_key;   // switch, ps2, nds, gba, …
    std::string system_label; // human label
    /** Stable delete key: "switch:<leaf>", "ps2:<file>", "file:<rel-under-saves>". */
    std::string game_key;
    std::string display_name;
    std::filesystem::path primary_path;
    std::uint64_t bytes = 0;
    /**
     * When non-zero (PS2 memcard), Users tab shows size as bytes/capacity_bytes (x/y).
     */
    std::uint64_t capacity_bytes = 0;
    /** Catalog id when this save resolves (exact or intent near-miss). */
    std::string catalog_game_id;
    /**
     * Disk basename is a near-miss for catalog_game_id but not catalog_save_stem_for.
     * Users tab warns; launch of that catalog game is refused for this user.
     */
    bool save_stem_mismatch = false;
    /** Expected basename when save_stem_mismatch (ROM / catalog save stem). */
    std::string expected_save_stem;
};

std::string save_system_label(std::string_view system_key);

/**
 * Collapse catalog gb / gbc into gb-gbc for Users-tab grouping (one
 * "Game Boy / Color" section). Other keys pass through unchanged.
 */
std::string normalize_save_browser_system_key(std::string_view system_key);

} // namespace archstreamer
