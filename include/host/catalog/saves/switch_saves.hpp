#pragma once

#include "host/catalog/saves/save_store.hpp"

#include <filesystem>
#include <string>
#include <string_view>

namespace archstreamer::saves {

/**
 * Switch saves, one directory per catalog entry:
 *   <user>/switch/saves/<stem>/            the player account's save
 *   <user>/switch/saves/<stem>/console/    what the game files under the console
 *
 * Yuzu writes into the first through a link. Ryujinx has a single "live" save per
 * title, which several entries (versions of a game) take turns in: before_launch()
 * puts the entry's save there and after_exit() brings it back.
 */
class SwitchSaves final : public SaveStore {
public:
    std::string_view kind() const override { return "switch"; }
    void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const override;
    std::vector<std::filesystem::path> find(const SaveUser& user, const std::string& stem) const override;
    void remove(const SaveUser& user, const std::string& key) const override;
    void rename(
        const SaveUser& user,
        const std::string& old_stem,
        const std::string& new_stem,
        std::vector<std::string>& effects) const override;
    void clear_system(const SaveUser& user) const override;
    void learn_titles(const std::filesystem::path& save_root) const override;
    void before_launch(const SaveUser& user, const SaveLaunch& launch) const override;
    void after_exit(const SaveUser& user, const SaveLaunch& launch) const override;
};

/**
 * The .m3m map of this catalog/ROM path: the file itself or one beside it with the
 * same stem. Empty when the title is a plain ROM.
 */
std::filesystem::path switch_m3m_map_for_title(const std::filesystem::path& content_path);

/**
 * The title id to file a session's saves under. With a .m3m map it comes from there,
 * else from what is on disk for this title. A plain ROM only has the id an earlier
 * session of the same stem left. Empty when unknown.
 */
std::string resolve_switch_title_id(
    const SaveUser& user,
    std::string_view content_stem,
    const std::filesystem::path& content_path = {},
    bool uses_m3m_map = false);

// Shared by the files that make up the store.

std::filesystem::path switch_entries_directory(const SaveUser& user);
std::filesystem::path switch_entry_directory(const SaveUser& user, std::string_view stem);

/** The title id an entry was last played as, or empty. */
std::string read_entry_title_id(const std::filesystem::path& entry);
void write_entry_title_id(const std::filesystem::path& entry, std::string_view title_id);

/** Files that are save data; not notes, nor folders someone put beside it. */
std::uint64_t switch_entry_bytes(const std::filesystem::path& entry);
bool switch_entry_has_account_save(const std::filesystem::path& entry);

/** An entry is about to be deleted: its save must not come back from Ryujinx. */
void forget_live_switch_save(const SaveUser& user, const std::string& stem);
void rename_live_switch_save(const SaveUser& user, const std::string& old_stem, const std::string& new_stem);

} // namespace archstreamer::saves
