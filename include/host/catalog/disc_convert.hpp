#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace archstreamer {

/**
 * Replacing disc images in the library with .chd files, which hold the same disc in
 * less space. A game keeps its name, and with it its catalog entry, metadata, art and
 * saves. The originals move to a backups folder; nothing here ever deletes them.
 */

struct DiscConvertOptions {
    std::filesystem::path rom_root;
    /** Empty means the Meta folder beside rom_root. */
    std::filesystem::path meta_root;
    /** Empty means the Backups folder beside rom_root. */
    std::filesystem::path backup_root;
};

enum class DiscKind {
    /** The file does not say; the user has to. */
    Unknown,
    Cd,
    Dvd,
};

/** One game in the catalog whose disc images can be converted. */
struct ConvertibleGame {
    std::string game_id;
    std::string display_name;
    std::string system_key;
    std::string system_name;
    /** The file the catalog lists: an .iso, .cue or .m3u. */
    std::filesystem::path catalog_path;
    /** Files to convert: catalog_path itself, or the cue sheets an .m3u lists. */
    std::vector<std::filesystem::path> discs;
    /** Everything that moves to the backups folder, tracks included. */
    std::vector<std::filesystem::path> originals;
    std::uintmax_t bytes = 0;
    DiscKind kind = DiscKind::Unknown;
    /** Why it cannot be converted, or empty. */
    std::string problem;
};

struct ConvertibleGames {
    std::vector<ConvertibleGame> games;
    /** What the backups folder holds now. */
    std::uintmax_t backup_bytes = 0;
    /** Why nothing can be converted, or empty. */
    std::string problem;
};

/** Scans the library, so run it off the UI thread. Throws when the scan does. */
ConvertibleGames find_convertible_games(const DiscConvertOptions& options);

struct DiscConvertOutcome {
    std::string display_name;
    bool ok = false;
    /** Why not, when !ok. The game is then as it was, unless this says otherwise. */
    std::string message;
    std::uintmax_t bytes_before = 0;
    std::uintmax_t bytes_after = 0;
};

struct DiscConvertReport {
    /** One per game asked for, in order. */
    std::vector<DiscConvertOutcome> games;
    bool cancelled = false;
};

struct DiscConvertProgress {
    /** 0 to 1, over all the games. */
    double done = 0;
    std::string current;
    /** "Converting disc 2 of 3". */
    std::string step;
};

/**
 * Convert games from find_convertible_games(), with every kind filled in. For each:
 * convert, verify, swap the files and scan the library. The game must then be in the
 * catalog under the same id, with no other game gone, or its files are put back.
 * @progress returns false to stop, which leaves the current game as it was.
 * Not for use while a host is running: it would go on launching the old files.
 */
DiscConvertReport convert_games(
    const std::vector<ConvertibleGame>& games,
    const DiscConvertOptions& options,
    const std::function<bool(const DiscConvertProgress&)>& progress = {});

} // namespace archstreamer
