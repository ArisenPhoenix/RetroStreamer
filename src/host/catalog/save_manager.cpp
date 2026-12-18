#include "host/catalog/save_manager.hpp"

#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/saves/save_format.hpp"

#include <algorithm>
#include <optional>
#include <stdexcept>
#include <unordered_set>
#include <utility>

namespace archstreamer {
namespace {

/** Every place saves can be. */
const saves::SaveFormat* const kFormats[] = {
    &saves::kSwitchSaves,
    &saves::kPs2Saves,
    &saves::kGameCubeSaves,
    &saves::kWiiSaves,
    &saves::kFileSaves,
};

const saves::SaveFormat* find_format(std::string_view kind) {
    for (const auto* format : kFormats) {
        if (format->kind == kind) {
            return format;
        }
    }
    return nullptr;
}

std::vector<SaveGameEntry> list_user_games(
    const std::filesystem::path& save_root,
    const std::string& username,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    const auto user_dir = save_root / username;
    std::vector<SaveGameEntry> out;
    for (const auto* format : kFormats) {
        format->list(out, username, user_dir, hints, meta);
    }
    std::sort(out.begin(), out.end(), [](const SaveGameEntry& a, const SaveGameEntry& b) {
        if (a.system_label != b.system_label) {
            return a.system_label < b.system_label;
        }
        return a.display_name < b.display_name;
    });
    return out;
}

SaveNameHints merge_save_name_hints(const SaveNameHints& base) {
    SaveNameHints merged = base;
    try {
        GameMetaStore meta;
        if (!meta.ready()) {
            return merged;
        }
        const auto from_meta = meta.save_name_hints();
        for (const auto& [key, value] : from_meta.by_stem) {
            merged.by_stem[key] = value;
        }
    } catch (...) {
        // Soft-fail: callers still have catalog/in-memory hints.
    }
    return merged;
}

} // namespace

void record_live_user_games(const std::vector<ActiveSaveSession>& sessions) {
    if (sessions.empty()) {
        return;
    }
    try {
        GameMetaStore meta;
        if (!meta.ready()) {
            return;
        }
        for (const auto& active : sessions) {
            if (!active.username.empty() && !active.game_id.empty()) {
                (void)meta.record_user_game(
                    active.username, active.game_id, active.system_key);
            }
        }
    } catch (...) {
        // Listing still works without the meta store.
    }
}

std::vector<SaveGameEntry> list_save_games(
    const std::filesystem::path& save_root,
    std::string_view username,
    std::string_view system_filter,
    const SaveNameHints& hints) {
    for (const auto* format : kFormats) {
        if (format->learn_titles != nullptr) {
            format->learn_titles(save_root);
        }
    }
    const auto merged_hints = merge_save_name_hints(hints);
    std::optional<GameMetaStore> meta_store;
    GameMetaStore* meta_ptr = nullptr;
    try {
        meta_store.emplace();
        if (meta_store->ready()) {
            meta_ptr = &*meta_store;
        }
    } catch (...) {
        meta_ptr = nullptr;
    }
    std::vector<SaveGameEntry> out;
    const auto users = username.empty()
        ? list_save_users(save_root)
        : std::vector<std::string>{std::string(username)};
    for (const auto& user : users) {
        if (!username.empty() && user != username) {
            continue;
        }
        if (!is_save_user_name(user)) {
            continue;
        }
        auto games = list_user_games(save_root, user, merged_hints, meta_ptr);
        const auto want = normalize_save_browser_system_key(system_filter);
        for (auto& game : games) {
            game.system_key = normalize_save_browser_system_key(game.system_key);
            game.system_label = save_system_label(game.system_key);
            if (!want.empty() && game.system_key != want) {
                continue;
            }
            out.push_back(std::move(game));
        }
    }
    return out;
}

std::vector<std::string> list_save_systems(
    const std::filesystem::path& save_root,
    std::string_view username,
    const SaveNameHints& hints) {
    std::unordered_set<std::string> keys;
    for (const auto& game : list_save_games(save_root, username, {}, hints)) {
        keys.insert(game.system_key);
    }
    std::vector<std::string> out(keys.begin(), keys.end());
    std::sort(out.begin(), out.end(), [](const std::string& a, const std::string& b) {
        return save_system_label(a) < save_system_label(b);
    });
    return out;
}

std::size_t delete_save_system(
    const std::filesystem::path& save_root,
    const std::string& username,
    std::string_view system_key,
    const SaveNameHints& hints) {
    if (!is_save_user_name(username)) {
        throw std::runtime_error("invalid username");
    }
    if (system_key.empty()) {
        throw std::runtime_error("system required");
    }
    auto games = list_save_games(save_root, username, system_key, hints);
    for (const auto& game : games) {
        delete_save_game(save_root, username, game.game_key);
    }

    if (const auto* format = find_format(system_key);
        format != nullptr && format->clear_system != nullptr) {
        format->clear_system(username, save_root / username);
    }
    return games.size();
}

void delete_save_game(
    const std::filesystem::path& save_root,
    const std::string& username,
    std::string_view game_key) {
    if (!is_save_user_name(username)) {
        throw std::runtime_error("invalid username");
    }
    const auto key = std::string(game_key);
    const auto user_dir = save_root / username;
    const auto colon = key.find(':');
    if (colon == std::string::npos) {
        throw std::runtime_error("invalid game key");
    }
    const auto kind = key.substr(0, colon);
    const auto rest = key.substr(colon + 1);
    if (rest.empty()) {
        throw std::runtime_error("invalid game key");
    }

    const auto* format = find_format(kind);
    if (format == nullptr) {
        throw std::runtime_error("unknown game key kind");
    }
    format->delete_game(username, user_dir, rest);
}

bool user_has_mismatched_save_for_game(
    const std::filesystem::path& save_root,
    std::string_view username,
    std::string_view game_id) {
    if (save_root.empty() || username.empty() || game_id.empty()) {
        return false;
    }
    try {
        for (const auto& game : list_save_games(save_root, username)) {
            if (game.save_stem_mismatch && game.catalog_game_id == game_id) {
                return true;
            }
        }
    } catch (...) {
        return false;
    }
    return false;
}

} // namespace archstreamer
