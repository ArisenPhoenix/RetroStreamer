#include "host/catalog/saves/save_helpers.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <system_error>
#include <utility>

namespace archstreamer::saves {

std::string to_lower(std::string value) {
    for (char& ch : value) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return value;
}

std::uint64_t directory_bytes(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return 0;
    }
    if (std::filesystem::is_regular_file(path, ec)) {
        return std::filesystem::file_size(path, ec);
    }
    std::uint64_t total = 0;
    if (!std::filesystem::is_directory(path, ec)) {
        return 0;
    }
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             path, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (entry.is_regular_file(ec)) {
            total += entry.file_size(ec);
        }
    }
    return total;
}

void remove_path_best_effort(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
}

void forget_played_game(const std::string& username, std::string_view game_id) {
    try {
        GameMetaStore meta;
        if (meta.ready()) {
            (void)meta.remove_user_game(username, game_id);
        }
    } catch (...) {
    }
}

void forget_played_system(const std::string& username, std::string_view system_key) {
    try {
        GameMetaStore meta;
        if (meta.ready()) {
            (void)meta.remove_user_games_for_system(username, system_key);
        }
    } catch (...) {
    }
}

void append_meta_system_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    std::string_view system_key,
    GameMetaStore* meta,
    const std::unordered_set<std::string>& skip_catalog_ids) {
    if (meta == nullptr || !meta->ready()) {
        return;
    }
    for (const auto& played : meta->list_user_games(username, system_key)) {
        if (skip_catalog_ids.contains(played.game_id)) {
            continue;
        }
        std::string display = played.game_id;
        if (const auto row = meta->find_by_id(played.game_id)) {
            display = row->display_name.empty() ? row->canonical_name : row->display_name;
            if (display.empty()) {
                display = played.game_id;
            }
        } else if (const auto row = meta->resolve(played.game_id, system_key)) {
            display = row->display_name;
        }
        std::string key;
        if (system_key == "ps2") {
            key = ps2_meta_game_key(played.game_id);
        } else if (system_key == "gamecube") {
            key = gamecube_meta_game_key(played.game_id);
        } else if (system_key == "wii") {
            key = wii_meta_game_key(played.game_id);
        } else {
            key = std::string(system_key) + ":id:" + played.game_id;
        }
        SaveGameEntry entry{
            username,
            std::string(system_key),
            save_system_label(system_key),
            std::move(key),
            std::move(display),
            {},
            0,
        };
        entry.catalog_game_id = played.game_id;
        out.push_back(std::move(entry));
    }
}

} // namespace archstreamer::saves
