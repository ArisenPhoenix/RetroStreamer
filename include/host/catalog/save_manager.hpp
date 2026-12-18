#pragma once

#include "host/catalog/save_entry.hpp"
#include "host/catalog/save_users.hpp"

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/**
 * @file
 * Host-side save browser: list and delete the game saves under each user profile
 * (Switch title leaves, PS2 memcards, Dolphin saves, RetroArch/melonDS files).
 *
 * Paths are relative to a save root (default ~/.local/share/archstreamer/saves).
 * The reserved "template" directory is never listed or deleted.
 */

/** One live host session writing a user's saves (for the Users browser). */
struct ActiveSaveSession {
    std::string username;
    std::string game_id;
    std::string system_key;
    std::string display_name;
    std::string content_path;
    int slot_index = -1;
};

/**
 * Record what live sessions are playing as user+game rows, so a game with no save
 * of its own yet (PS2 and others) still shows up. Call before listing saves.
 */
void record_live_user_games(const std::vector<ActiveSaveSession>& sessions);

/**
 * Enumerate game saves for one user (or all users when username empty).
 * system_filter empty → all systems. hints optional (from host catalog).
 */
std::vector<SaveGameEntry> list_save_games(
    const std::filesystem::path& save_root,
    std::string_view username = {},
    std::string_view system_filter = {},
    const SaveNameHints& hints = {});

/**
 * PS2 memcard images that exist under save_root, across every user. Directory
 * listing only; feed the result to `ps2_memcard_prewarm()` on a worker thread
 * so `list_save_games` can report PS2 sizes without blocking on a disk parse.
 */
std::vector<std::filesystem::path> list_ps2_memcard_images(
    const std::filesystem::path& save_root);

/** Distinct system_key values present for the user (or all users). */
std::vector<std::string> list_save_systems(
    const std::filesystem::path& save_root,
    std::string_view username = {},
    const SaveNameHints& hints = {});

/** Delete every save entry for this user+system_key. */
std::size_t delete_save_system(
    const std::filesystem::path& save_root,
    const std::string& username,
    std::string_view system_key,
    const SaveNameHints& hints = {});

/** Delete one game save (and companions / Switch emulator mirrors). */
void delete_save_game(
    const std::filesystem::path& save_root,
    const std::string& username,
    std::string_view game_key);

/**
 * True when username has a RetroArch-style save whose basename near-matches
 * game_id but is not the expected catalog save stem (e.g. "Title v1.1" vs
 * "Title (1.1)"). Catalog stays unlocked; refuse launch until renamed.
 */
bool user_has_mismatched_save_for_game(
    const std::filesystem::path& save_root,
    std::string_view username,
    std::string_view game_id);

} // namespace archstreamer
