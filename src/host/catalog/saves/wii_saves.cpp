#include "host/catalog/saves/dolphin_saves.hpp"
#include "host/catalog/saves/save_helpers.hpp"
#include "host/catalog/saves/save_store.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace archstreamer::saves {

namespace {

std::optional<std::string> wii_title_low_to_game_code(std::string_view low_hex) {
    if (low_hex.size() != 8) {
        return std::nullopt;
    }
    std::string code;
    code.resize(4);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto hi = low_hex[i * 2];
        const auto lo = low_hex[i * 2 + 1];
        auto nibble = [](char c) -> int {
            if (c >= '0' && c <= '9') {
                return c - '0';
            }
            if (c >= 'a' && c <= 'f') {
                return 10 + (c - 'a');
            }
            if (c >= 'A' && c <= 'F') {
                return 10 + (c - 'A');
            }
            return -1;
        };
        const int a = nibble(hi);
        const int b = nibble(lo);
        if (a < 0 || b < 0) {
            return std::nullopt;
        }
        code[i] = static_cast<char>((a << 4) | b);
        if (!std::isalnum(static_cast<unsigned char>(code[i]))) {
            return std::nullopt;
        }
    }
    return code;
}

/**
 * Wii saves are in Dolphin's copy of the console's memory, one folder per title id. A
 * game is "title:<high>/<low>", the two halves of that id, or "id:<catalog id>" when it
 * was played but has no save.
 */
class WiiSaves final : public SaveStore {
public:
    std::string_view kind() const override { return "wii"; }
    void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const override;

    /** None is named after the game, so a rename has nothing to do here. */
    std::vector<std::filesystem::path> find(const SaveUser&, const std::string&) const override {
        return {};
    }

    void remove(const SaveUser& user, const std::string& key) const override;

    /** The saves went one by one; the rest of the folder is console settings. */
    void clear_system(const SaveUser& user) const override {
        forget_played_system(user.name, "wii");
    }
};

void WiiSaves::list(
    std::vector<SaveGameEntry>& out,
    const SaveUser& user,
    const SaveNameHints& hints,
    GameMetaStore* meta) const {
    std::error_code ec;
    std::unordered_set<std::string> seen_catalog;
    std::unordered_set<std::string> seen_titles;
    for (const auto& folder : dolphin_user_folders(user.directory)) {
        for (const auto& high_entry : std::filesystem::directory_iterator(folder / "Wii" / "title", ec)) {
            if (!high_entry.is_directory(ec)) {
                continue;
            }
            const auto high = high_entry.path().filename().string();
            // Disc games are under 00010000; skip system titles (00000001, …).
            if (high != "00010000" && high != "00010001" && high != "00010004") {
                continue;
            }
            for (const auto& low_entry : std::filesystem::directory_iterator(high_entry.path(), ec)) {
                if (!low_entry.is_directory(ec)) {
                    continue;
                }
                const auto low = low_entry.path().filename().string();
                const auto data_dir = low_entry.path() / "data";
                std::uint64_t bytes = 0;
                if (std::filesystem::is_directory(data_dir, ec)) {
                    bytes = directory_bytes(data_dir);
                } else {
                    bytes = directory_bytes(low_entry.path());
                }
                if (bytes == 0) {
                    continue;
                }
                if (!seen_titles.insert(to_lower(high + "/" + low)).second) {
                    continue; // An older copy of a save that is in use elsewhere.
                }
                const auto game_code = wii_title_low_to_game_code(low).value_or(low);
                std::string display = game_code;
                std::string catalog_id;
                if (auto hit = resolve_dolphin_title("wii", game_code, game_code, hints, meta)) {
                    display = hit->second;
                }
                if (meta != nullptr && meta->ready()) {
                    if (auto row = meta->resolve(game_code, "wii")) {
                        catalog_id = row->game_id;
                        if (!row->display_name.empty()) {
                            display = row->display_name;
                        }
                    } else if (auto row = meta->resolve(display, "wii")) {
                        catalog_id = row->game_id;
                    }
                }
                SaveGameEntry entry{
                    user.name,
                    "wii",
                    save_system_label("wii"),
                    "wii:title:" + high + "/" + low,
                    std::move(display),
                    std::filesystem::is_directory(data_dir, ec) ? data_dir : low_entry.path(),
                    bytes,
                };
                entry.catalog_game_id = catalog_id;
                if (!catalog_id.empty()) {
                    seen_catalog.insert(catalog_id);
                }
                out.push_back(std::move(entry));
            }
        }
    }
    append_meta_system_entries(out, user.name, "wii", meta, seen_catalog);
}

void WiiSaves::remove(const SaveUser& user, const std::string& key) const {
    if (key.rfind("id:", 0) == 0) {
        forget_played_game(user.name, key.substr(3));
        return;
    }
    // Exactly <8 hex digits>/<8 hex digits>: anything else could name a folder of more games.
    const auto title = key.rfind("title:", 0) == 0 ? key.substr(6) : std::string{};
    if (title.size() != 17 || title[8] != '/'
        || title.find_first_not_of("0123456789abcdefABCDEF/") != std::string::npos
        || title.find('/') != title.rfind('/')) {
        throw std::runtime_error("invalid wii game key");
    }
    // An older copy goes too, or it would show up as the save.
    for (const auto& folder : dolphin_user_folders(user.directory)) {
        remove_path_best_effort(folder / "Wii" / "title" / title);
    }
}

} // namespace

const SaveStore& wii_saves() {
    static const WiiSaves store;
    return store;
}

} // namespace archstreamer::saves
