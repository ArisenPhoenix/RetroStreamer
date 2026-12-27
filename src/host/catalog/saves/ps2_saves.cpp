#include "host/catalog/saves/save_helpers.hpp"
#include "host/catalog/saves/save_store.hpp"

#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/save_manager.hpp"
#include "host/emulators/ps2_memcard.hpp"

#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace archstreamer::saves {

namespace {

/** Memcard images PCSX2 keeps for one user, whether or not they exist yet. */
std::vector<std::filesystem::path> ps2_memcard_paths(const std::filesystem::path& user_dir) {
    const auto cards_dir = user_dir / "pcsx2" / "memcards";
    return {cards_dir / "Mcd001.ps2", cards_dir / "Mcd002.ps2"};
}

/**
 * PCSX2 keeps every game of a user on the same two memory cards. A game is
 * "id:<catalog id>" and listed once it was played; its size is what it uses there.
 */
class Ps2Saves final : public SaveStore {
public:
    std::string_view kind() const override { return "ps2"; }
    void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const override;

    /** No file is one game's alone, and nothing on a card has our name for the game. */
    std::vector<std::filesystem::path> find(const SaveUser&, const std::string&) const override {
        return {};
    }

    /** Only takes the game off the list: its save stays on the card with the others. */
    void remove(const SaveUser& user, const std::string& key) const override {
        if (key.rfind("id:", 0) != 0) {
            throw std::runtime_error("invalid ps2 game key");
        }
        forget_played_game(user.name, key.substr(3));
    }

    /** This does delete the saves, cards and all. */
    void clear_system(const SaveUser& user) const override {
        forget_played_system(user.name, "ps2");
        const auto cards = user.directory / "pcsx2" / "memcards";
        remove_path_best_effort(cards);
        std::error_code ec;
        std::filesystem::create_directories(cards, ec);
    }
};

void Ps2Saves::list(
    std::vector<SaveGameEntry>& out,
    const SaveUser& user,
    const SaveNameHints&,
    GameMetaStore* meta) const {
    if (meta == nullptr || !meta->ready()) {
        return;
    }

    std::vector<Ps2MemcardUsage> cards;
    std::uint64_t capacity = 0;
    for (const auto& card_path : ps2_memcard_paths(user.directory)) {
        if (auto usage = read_ps2_memcard_usage(card_path)) {
            capacity += usage->capacity_bytes;
            cards.push_back(std::move(*usage));
        }
    }

    auto serial_for_game = [&](std::string_view game_id) -> std::string {
        for (const auto& alias : meta->list_aliases(game_id)) {
            if (alias.alias_kind == game_meta_alias::kSerial
                || alias.alias_kind == game_meta_alias::kPs2Product) {
                if (!alias.alias_value.empty()) {
                    return alias.alias_value;
                }
            }
        }
        return {};
    };

    for (const auto& played : meta->list_user_games(user.name, "ps2")) {
        std::string display = played.game_id;
        std::string content_stem;
        std::string serial;
        if (const auto row = meta->find_by_id(played.game_id)) {
            display = row->display_name.empty() ? row->canonical_name : row->display_name;
            if (display.empty()) {
                display = played.game_id;
            }
            content_stem = row->content_stem;
        } else if (const auto row = meta->resolve(played.game_id, "ps2")) {
            display = row->display_name;
            content_stem = row->content_stem;
        }
        serial = serial_for_game(played.game_id);

        std::uint64_t bytes = 0;
        for (const auto& card : cards) {
            if (auto hit = ps2_memcard_bytes_for_game(card, display, content_stem, serial)) {
                bytes += *hit;
            }
        }

        SaveGameEntry entry{
            user.name,
            "ps2",
            save_system_label("ps2"),
            ps2_meta_game_key(played.game_id),
            std::move(display),
            {},
            bytes,
        };
        entry.capacity_bytes = capacity;
        entry.catalog_game_id = played.game_id;
        out.push_back(std::move(entry));
    }
}

} // namespace

const SaveStore& ps2_saves() {
    static const Ps2Saves store;
    return store;
}

} // namespace archstreamer::saves

namespace archstreamer {

std::vector<std::filesystem::path> list_ps2_memcard_images(
    const std::filesystem::path& save_root) {
    std::vector<std::filesystem::path> images;
    for (const auto& user : list_save_users(save_root)) {
        for (auto& card_path : saves::ps2_memcard_paths(save_root / user)) {
            std::error_code ec;
            if (std::filesystem::is_regular_file(card_path, ec)) {
                images.push_back(std::move(card_path));
            }
        }
    }
    return images;
}

} // namespace archstreamer
