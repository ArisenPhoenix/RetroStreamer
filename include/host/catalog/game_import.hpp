#pragma once

#include "common/protocol.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/**
 * Registering games from a path: put the file where the catalog scan looks, under
 * the name the scan expects, with the Meta JSON it needs (and the .m3m, for a
 * Switch game with an update or DLC). game_recognition.hpp fills in the requests.
 */

struct ImportSystem {
    std::string key;
    std::string name;
};

/** Another file to unpack along with a game. */
struct GameImportMember {
    /** Path in the archive. */
    std::string entry;
    /** Path beside the game. */
    std::string relative;
    std::uintmax_t bytes = 0;
};

/** An update or DLC for a Switch game. */
struct GameImportAddon {
    std::filesystem::path source;
    /** Path in the archive when source is one. */
    std::string member;
    std::uintmax_t bytes = 0;
    std::string title_id;
    bool update = false;
    std::string version;
};

/** What the user says about one game. */
struct GameImportRequest {
    std::filesystem::path source;
    /** Path of the game in the archive, when source is one that has to be unpacked. */
    std::string member;
    std::uintmax_t member_bytes = 0;
    std::vector<GameImportMember> member_companions;
    /** Why source cannot be used, if looking at it already showed that. */
    std::string problem;
    std::string system_key;
    std::string display_name;
    std::string version;
    std::string language = "en";
    std::string region;
    bool supports_singleplayer = true;
    bool supports_multiplayer = false;
    std::uint8_t min_players = 1;
    std::uint8_t max_players = 1;

    /** Switch: files to put in the game's DLC folder. */
    std::vector<GameImportAddon> addons;
    /** Switch: has an update or DLC, so it is registered through an .m3m of these. */
    bool switch_addons = false;
    std::string title_id;
    /** Empty means switch_patch_title_id(title_id). */
    std::string patch_title_id;
    /** Empty means display_name. */
    std::string base;
    /** Optional; linked where it is, never copied. */
    std::filesystem::path texture_pack;
    /**
     * Switch: the file is a cartridge of several games and title_id is one of them.
     * Each is a request of its own with the same source, and they share one ROM.
     */
    bool rom_has_several_games = false;
};

struct GameImportOptions {
    std::filesystem::path rom_root;
    /** Empty means the Meta folder beside rom_root. */
    std::filesystem::path meta_root;
    /** Empty means the DLC folder beside rom_root. */
    std::filesystem::path dlc_root;
    /** Move files into the library instead of copying them. Archives stay where they are. */
    bool move_files = false;
};

struct GameImportFile {
    std::filesystem::path from;
    std::filesystem::path to;
    std::uintmax_t bytes = 0;
    /** What to call it while working on it: "the game", "DLC 2 of 5". */
    std::string what = "the game";
    /** Path in the archive when from is one. */
    std::string member;
    /** An .nsz or .xcz, which has to be decompressed: Ryujinx cannot open those. */
    bool compressed = false;
    /** Already in the library, so only its name changes. */
    bool in_place = false;
    /** Other games in the list use this file too: whichever comes first brings it in. */
    bool shared = false;
};

/** What registering one game would do. Nothing is written while problems is not empty. */
struct GameImportPlan {
    /** The game as the scan will read it back. */
    GameInfo info;
    /** The file the catalog lists: the ROM, playlist or .m3m. */
    std::filesystem::path catalog_path;
    std::filesystem::path meta_path;
    /** Meta JSON the ROM already has, when it has to be renamed with it. */
    std::filesystem::path old_meta_path;
    /** Files to bring in, or the one rename of a file already in the library. */
    std::vector<GameImportFile> files;
    bool in_library = false;
    /** Where updates and DLC go; empty when there are none. */
    std::filesystem::path addon_folder;
    /** Contents of the .m3m to write; empty when there is none. */
    std::string m3m_text;
    /** Lowercased file names the scan will hide, because this entry stands for them. */
    std::vector<std::string> hides;
    std::vector<std::string> problems;
    std::vector<std::string> notes;
};

/** The library and catalog as they are now. Build a new one after registering games. */
class GameImportContext {
public:
    explicit GameImportContext(GameImportOptions options);
    ~GameImportContext();
    GameImportContext(const GameImportContext&) = delete;
    GameImportContext& operator=(const GameImportContext&) = delete;

    /** Problems of a request appear on its own plan, in the same order. */
    std::vector<GameImportPlan> plan(const std::vector<GameImportRequest>& requests) const;

    struct Library;

private:
    GameImportOptions options_;
    std::unique_ptr<Library> library_;
};

/** The path as the scan would spell it, if it is under rom_root. */
std::optional<std::filesystem::path> import_library_path(
    const std::filesystem::path& path,
    const std::filesystem::path& rom_root);

/** Systems that can run a file of this type. Empty for a type no system reads. */
std::vector<ImportSystem> import_systems_for(const std::filesystem::path& source);

/** File extensions that can be registered, archives included, without the dot. */
const std::vector<std::string>& importable_extensions();

/** The update's title id for a base game's title id. Empty when it is not a base id. */
std::string switch_patch_title_id(std::string_view title_id);

struct GameImportOutcome {
    std::string display_name;
    std::filesystem::path catalog_path;
    bool ok = false;
    /** Why not, when !ok. */
    std::string message;
};

struct GameImportReport {
    /** One per request, in order. */
    std::vector<GameImportOutcome> games;
    bool cancelled = false;
};

struct GameImportProgress {
    std::uintmax_t bytes_done = 0;
    std::uintmax_t bytes_total = 0;
    /** The game being registered; empty while checking the catalog at the end. */
    std::string current;
    /** What is happening to it: "Unpacking DLC 2 of 5". */
    std::string step;
    /** How far that step is. step_total is 0 when it has no size. */
    std::uintmax_t step_done = 0;
    std::uintmax_t step_total = 0;
};

/**
 * Register every game, then scan the library to confirm the catalog lists each one.
 * Changes nothing if any request has a problem. A game that fails part way is
 * undone; the others still go ahead. Copies can take minutes: run it off the UI
 * thread. @progress returns false to cancel, which undoes the game being copied.
 */
GameImportReport register_games(
    const std::vector<GameImportRequest>& requests,
    const GameImportOptions& options,
    const std::function<bool(const GameImportProgress&)>& progress = {});

} // namespace archstreamer
