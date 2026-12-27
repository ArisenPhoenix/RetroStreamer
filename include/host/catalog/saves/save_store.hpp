#pragma once

#include "host/catalog/save_entry.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {
class GameMetaStore;
}

namespace archstreamer::saves {

/** One user's folder below the save root. */
struct SaveUser {
    std::string name;
    std::filesystem::path directory;
};

/** The game a session starts, as its saves are filed. */
struct SaveLaunch {
    /** Catalog content stem, e.g. "Kart Racer (1.2)". */
    std::string stem;
    /** The console's own id for the title. Empty when unknown or when there is none. */
    std::string title_id;
    /** Catalog system key, e.g. "gba". Only the stores that serve several systems need it. */
    std::string system_key = {};
};

/**
 * One way saves are stored. Callers name a user and a game; only the store knows
 * which files that means.
 *
 * To support another way, derive from this, say what list() and find() return, and
 * add it to save_stores(). Override the rest only where the default does not fit.
 * A store whose files hold several games' saves must override remove() and rename().
 */
class SaveStore {
public:
    virtual ~SaveStore() = default;

    /** What its game keys start with, before the colon. */
    virtual std::string_view kind() const = 0;

    /** Add one user's saves to `out`. `meta` is null when the database is unavailable. */
    virtual void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const = 0;

    /** The files and folders that are this game's save and nothing else's. */
    virtual std::vector<std::filesystem::path> find(
        const SaveUser& user,
        const std::string& stem) const = 0;

    /**
     * Delete one game; `key` is its game key after the colon. Throws if malformed.
     * Default: the key is the stem, and everything find() returns goes.
     */
    virtual void remove(const SaveUser& user, const std::string& key) const;

    /**
     * Follow a game whose stem changed, noting each step in `effects`.
     * Default: whatever find() returns gets the new stem in place of the old one.
     */
    virtual void rename(
        const SaveUser& user,
        const std::string& old_stem,
        const std::string& new_stem,
        std::vector<std::string>& effects) const;

    /** Remove what is left once every listed game of the system has been deleted. */
    virtual void clear_system(const SaveUser&) const {}

    /** Teach the metadata store title ids found under any user, before listing. */
    virtual void learn_titles(const std::filesystem::path& /*save_root*/) const {}

    // For emulators that keep saves somewhere of their own. Most write straight into
    // the user's folder, so there is nothing to do.
    virtual void before_launch(const SaveUser&, const SaveLaunch&) const {}
    virtual void after_exit(const SaveUser&, const SaveLaunch&) const {}
};

/** Every place saves can be. */
const std::vector<const SaveStore*>& save_stores();

/** nullptr when no store has that kind. */
const SaveStore* find_save_store(std::string_view kind);

const SaveStore& switch_saves();
const SaveStore& ps2_saves();
const SaveStore& gamecube_saves();
const SaveStore& wii_saves();
const SaveStore& file_saves();

} // namespace archstreamer::saves
