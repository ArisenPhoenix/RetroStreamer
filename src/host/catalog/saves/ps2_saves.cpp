#include "host/catalog/saves/save_format.hpp"

#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/save_manager.hpp"
#include "host/emulators/ps2_memcard.hpp"

#include <optional>
#include <system_error>
#include <utility>

namespace archstreamer::saves {

namespace {

/** Memcard images PCSX2 keeps for one user, whether or not they exist yet. */
std::vector<std::filesystem::path> ps2_memcard_paths(const std::filesystem::path& user_dir) {
    const auto cards_dir = user_dir / "pcsx2" / "memcards";
    return {cards_dir / "Mcd001.ps2", cards_dir / "Mcd002.ps2"};
}

void append_ps2_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    const std::filesystem::path& user_dir,
    const SaveNameHints&,
    GameMetaStore* meta) {
    if (meta == nullptr || !meta->ready()) {
        return;
    }

    std::vector<Ps2MemcardUsage> cards;
    std::uint64_t capacity = 0;
    for (const auto& card_path : ps2_memcard_paths(user_dir)) {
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

    for (const auto& played : meta->list_user_games(username, "ps2")) {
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
            username,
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

void delete_ps2_game(
    const std::string& username,
    const std::filesystem::path& user_dir,
    const std::string& rest) {
    // Meta-backed association: ps2:id:<catalog_game_id>
    if (rest.rfind("id:", 0) == 0) {
        forget_played_game(username, rest.substr(3));
        return;
    }
    // Legacy memcard filename cleanup (no longer listed, but still removable).
    const auto cards = user_dir / "pcsx2" / "memcards";
    remove_path_best_effort(cards / rest);
    std::error_code ec;
    if (std::filesystem::is_directory(cards, ec)) {
        const auto prefix = rest + ".";
        for (const auto& entry : std::filesystem::directory_iterator(cards, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const auto name = entry.path().filename().string();
            if (name.rfind(prefix, 0) == 0) {
                remove_path_best_effort(entry.path());
            }
        }
    }
}

void clear_ps2_saves(
    const std::string& username,
    const std::filesystem::path& user_dir) {
    forget_played_system(username, "ps2");
    remove_path_best_effort(user_dir / "pcsx2" / "memcards");
    std::error_code ec;
    std::filesystem::create_directories(user_dir / "pcsx2" / "memcards", ec);
}

} // namespace

const SaveFormat kPs2Saves{
    "ps2",
    append_ps2_entries,
    delete_ps2_game,
    clear_ps2_saves,
};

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
