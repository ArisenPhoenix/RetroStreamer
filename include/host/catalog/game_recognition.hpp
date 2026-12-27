#pragma once

#include "host/catalog/game_import.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/**
 * Working out which games a set of files holds. What a file says about itself wins
 * (disc and Switch headers), then the tags in its name; comparing names only decides
 * which game an update or DLC goes with.
 */

struct GameImportFindings {
    std::vector<GameImportRequest> games;
    /** Updates and DLC whose game is not among them. */
    std::vector<GameImportAddon> orphan_addons;
    /** Things the user should know: files left out, and why. */
    std::vector<std::string> notes;
};

/**
 * Find the games in @paths. A folder stands for the files directly in it; folders
 * inside it are not opened. Archives are looked into, not unpacked. Can take some
 * seconds: run it off the UI thread. Setting @stop ends it early.
 */
GameImportFindings recognise_games(
    const std::vector<std::filesystem::path>& paths,
    const GameImportOptions& options,
    const std::atomic<bool>* stop = nullptr);

/** What a file name says. */
struct GameNameParts {
    std::string title;
    std::string version;
    std::string language;
    std::string region;
    std::string title_id;
    bool update = false;
    bool dlc = false;
};
/** @stem is a file name without its extension. */
GameNameParts read_game_name(std::string stem);

/** 0 for unrelated titles, 1 for the same one bar case, accents and punctuation. */
double title_similarity(std::string_view a, std::string_view b);

/** What the first 64 KiB of a file say. */
struct GameFileFacts {
    std::string system_key;
    std::string title_id;
    /** Size the file must at least have; 0 when it does not say. */
    std::uintmax_t full_size = 0;
};
GameFileFacts read_game_header(std::string_view head, std::string_view extension);

/**
 * How many games a Switch cartridge holds, given the bytes its secure partition starts
 * with; 0 when they are not that.
 */
std::size_t games_on_cartridge(std::string_view partition);

/** Why this file or archive cannot be complete, or empty. */
std::string incomplete_file_message(const std::filesystem::path& file);

/** The other files a playlist, cue sheet or .m3m needs. */
struct GameCompanions {
    /** Relative to its folder. */
    std::vector<std::filesystem::path> files;
    /** Lowercased names the scan hides, because this file stands for them. */
    std::vector<std::string> hides;
};
/** Throws std::runtime_error with the reason when they cannot be brought along. */
GameCompanions companions_of(const std::filesystem::path& source);

} // namespace archstreamer
