#include "host/catalog/saves/dolphin_saves.hpp"
#include "host/catalog/saves/save_helpers.hpp"
#include "host/catalog/saves/save_store.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace archstreamer::saves {

namespace {

bool read_gci_identity(
    const std::filesystem::path& path,
    std::string& game_code,
    std::string& internal_name) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    char header[0x40]{};
    in.read(header, sizeof(header));
    if (in.gcount() < 6) {
        return false;
    }
    game_code.assign(header, 4);
    for (char ch : game_code) {
        if (!std::isalnum(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    internal_name.assign(header + 0x08, 32);
    const auto nul = internal_name.find('\0');
    if (nul != std::string::npos) {
        internal_name.resize(nul);
    }
    while (!internal_name.empty()
           && (internal_name.back() == ' ' || internal_name.back() == '\0')) {
        internal_name.pop_back();
    }
    return !game_code.empty();
}

/** Parse Dolphin export name "01-GXXE-PokemonXD.gci" → comment after game code. */
std::string gci_filename_comment(const std::filesystem::path& path) {
    const auto stem = path.stem().string();
    // NN-GAME-Comment
    const auto first = stem.find('-');
    if (first == std::string::npos) {
        return {};
    }
    const auto second = stem.find('-', first + 1);
    if (second == std::string::npos || second + 1 >= stem.size()) {
        return {};
    }
    return stem.substr(second + 1);
}

struct GciFile {
    std::filesystem::path path;
    std::string game_code;
    std::string internal_name;
};

/** Every save on the memory cards below a "GC" folder. */
std::vector<GciFile> read_gci_files(const std::filesystem::path& gc_root) {
    std::vector<GciFile> found;
    std::error_code ec;
    if (!std::filesystem::is_directory(gc_root, ec)) {
        return found;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             gc_root, std::filesystem::directory_options::skip_permission_denied, ec)) {
        GciFile file{entry.path(), {}, {}};
        if (entry.is_regular_file(ec) && to_lower(entry.path().extension().string()) == ".gci"
            && read_gci_identity(file.path, file.game_code, file.internal_name)) {
            found.push_back(std::move(file));
        }
    }
    return found;
}

/**
 * GameCube saves are .gci files on Dolphin's memory card folders, and tell the game by
 * the code of its disc. A game is "gci:<code>", or "id:<catalog id>" when it was played
 * but has no save.
 */
class GameCubeSaves final : public SaveStore {
public:
    std::string_view kind() const override { return "gamecube"; }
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
        forget_played_system(user.name, "gamecube");
    }
};

void GameCubeSaves::list(
    std::vector<SaveGameEntry>& out,
    const SaveUser& user,
    const SaveNameHints& hints,
    GameMetaStore* meta) const {
    std::vector<std::filesystem::path> cards;
    std::error_code ec;
    for (const auto& folder : dolphin_user_folders(user.directory)) {
        if (std::filesystem::is_directory(folder / "GC", ec)) {
            cards.push_back(folder / "GC");
        }
    }
    if (cards.empty()) {
        return;
    }

    struct Group {
        std::filesystem::path primary;
        std::filesystem::path card;
        std::uint64_t bytes = 0;
        std::string game_code;
        std::string label;
        std::string catalog_game_id;
        std::string display;
    };
    std::unordered_map<std::string, Group> by_code;

    for (const auto& card : cards) {
        for (const auto& [path, game_code, internal_name] : read_gci_files(card)) {
            const auto code_key = to_lower(game_code);
            auto& group = by_code[code_key];
            if (!group.primary.empty() && group.card != card) {
                continue; // An older copy of a save that is in use elsewhere.
            }
            group.bytes += directory_bytes(path);
            if (group.primary.empty()) {
                group.primary = path;
                group.card = card;
                group.game_code = game_code;
                group.label = internal_name;
                if (group.label.empty()) {
                    group.label = gci_filename_comment(path);
                }
                if (group.label.empty()) {
                    group.label = game_code;
                }
                if (auto hit = resolve_dolphin_title(
                        "gamecube", game_code, group.label, hints, meta)) {
                    group.display = hit->second;
                    if (meta != nullptr && meta->ready()) {
                        if (auto row = meta->resolve(hit->second, "gamecube")) {
                            group.catalog_game_id = row->game_id;
                        } else if (auto row = meta->resolve(game_code, "gamecube")) {
                            group.catalog_game_id = row->game_id;
                        }
                    }
                } else {
                    group.display = group.label;
                }
                if (group.catalog_game_id.empty() && meta != nullptr && meta->ready()) {
                    if (auto row = meta->resolve(game_code, "gamecube")) {
                        group.catalog_game_id = row->game_id;
                        if (!row->display_name.empty()) {
                            group.display = row->display_name;
                        }
                    }
                }
                if (!group.catalog_game_id.empty() && meta != nullptr && meta->ready()) {
                    // Remember disc game code so later resolves hit without stem heuristics.
                    (void)meta->upsert_alias(
                        game_meta_alias::kSerial,
                        to_lower(game_code),
                        "gamecube",
                        group.catalog_game_id);
                }
            }
        }
    }

    std::unordered_set<std::string> seen_catalog;
    for (auto& [_, group] : by_code) {
        if (group.bytes == 0 || group.game_code.empty()) {
            continue;
        }
        SaveGameEntry entry{
            user.name,
            "gamecube",
            save_system_label("gamecube"),
            "gamecube:gci:" + group.game_code,
            group.display.empty() ? group.game_code : group.display,
            group.primary,
            group.bytes,
        };
        entry.catalog_game_id = group.catalog_game_id;
        if (!entry.catalog_game_id.empty()) {
            seen_catalog.insert(entry.catalog_game_id);
        }
        out.push_back(std::move(entry));
    }
    append_meta_system_entries(out, user.name, "gamecube", meta, seen_catalog);
}

void GameCubeSaves::remove(const SaveUser& user, const std::string& key) const {
    if (key.rfind("id:", 0) == 0) {
        forget_played_game(user.name, key.substr(3));
        return;
    }
    if (key.rfind("gci:", 0) != 0) {
        throw std::runtime_error("invalid gamecube game key");
    }
    // An older copy goes too, or it would show up as the save.
    const auto game_code = to_lower(key.substr(4));
    for (const auto& folder : dolphin_user_folders(user.directory)) {
        for (const auto& file : read_gci_files(folder / "GC")) {
            if (to_lower(file.game_code) == game_code) {
                remove_path_best_effort(file.path);
            }
        }
    }
}

} // namespace

const SaveStore& gamecube_saves() {
    static const GameCubeSaves store;
    return store;
}

} // namespace archstreamer::saves
