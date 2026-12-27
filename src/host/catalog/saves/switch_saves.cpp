#include "host/catalog/saves/save_format.hpp"

#include "common/game_identity.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/save_users.hpp"
#include "host/emulators/switch_save_share.hpp"

#include <nlohmann/json.hpp>

#include <cctype>
#include <cstdio>
#include <fstream>
#include <optional>
#include <system_error>
#include <utility>

namespace archstreamer::saves {

namespace {

bool looks_like_title_id(std::string_view value) {
    if (value.size() != 16) {
        return false;
    }
    for (char ch : value) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) {
            return false;
        }
    }
    return value.rfind("0100", 0) == 0;
}

std::optional<std::uint64_t> read_le_u64(const std::filesystem::path& path, std::size_t offset) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    in.seekg(static_cast<std::streamoff>(offset));
    std::uint64_t value = 0;
    in.read(reinterpret_cast<char*>(&value), sizeof(value));
    if (!in) {
        return std::nullopt;
    }
    return value;
}

std::string title_id_from_extra_data(const std::filesystem::path& extra_data) {
    const auto value = read_le_u64(extra_data, 0);
    if (!value.has_value()) {
        return {};
    }
    return normalize_switch_title_id(
        [&] {
            char buf[17];
            std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(*value));
            return std::string(buf);
        }());
}

std::string read_ryujinx_gui_title(
    const std::filesystem::path& user_dir,
    std::string_view title_id) {
    const auto tid = normalize_switch_title_id(title_id);
    if (tid.empty()) {
        return {};
    }
    const auto path = user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "games" / tid / "gui"
        / "metadata.json";
    std::ifstream in(path);
    if (!in) {
        return {};
    }
    try {
        const auto json = nlohmann::json::parse(in);
        auto title = json.value("title", "");
        while (!title.empty() && (title.back() == ' ' || title.back() == '\n')) {
            title.pop_back();
        }
        return title;
    } catch (...) {
        return {};
    }
}

/** Learn title-id → catalog aliases from every user's Ryujinx GUI metadata. */
void harvest_ryujinx_title_aliases(const std::filesystem::path& save_root) {
    try {
        GameMetaStore meta;
        if (!meta.ready()) {
            return;
        }
        std::error_code ec;
        for (const auto& user : list_save_users(save_root)) {
            const auto games_root =
                save_root / user / "ryujinx" / "xdg-config" / "Ryujinx" / "games";
            if (!std::filesystem::is_directory(games_root, ec)) {
                continue;
            }
            for (const auto& entry : std::filesystem::directory_iterator(games_root, ec)) {
                if (!entry.is_directory(ec)) {
                    continue;
                }
                const auto leaf = entry.path().filename().string();
                if (!looks_like_title_id(leaf)) {
                    continue;
                }
                const auto tid = normalize_switch_title_id(leaf);
                if (meta.resolve(tid, "switch").has_value()) {
                    continue;
                }
                const auto title = read_ryujinx_gui_title(save_root / user, tid);
                if (title.empty()) {
                    continue;
                }
                (void)meta.learn_switch_title_id(tid, title);
            }
        }
    } catch (...) {
        // Soft-fail.
    }
}

void append_switch_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    const std::filesystem::path& user_dir,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    const auto switch_root = user_dir / "switch" / "saves";
    std::error_code ec;
    if (!std::filesystem::is_directory(switch_root, ec)) {
        return;
    }
    for (const auto& entry : std::filesystem::directory_iterator(switch_root, ec)) {
        // Friendly name symlinks are not save roots (catalog stems are real dirs).
        if (entry.is_symlink(ec)) {
            continue;
        }
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto leaf = entry.path().filename().string();
        if (leaf.empty() || leaf == "." || leaf == "..") {
            continue;
        }
        // Count only payload files (ignore .title_id / claim markers).
        std::uint64_t bytes = 0;
        for (const auto& file : std::filesystem::directory_iterator(entry.path(), ec)) {
            if (!file.is_regular_file(ec)) {
                continue;
            }
            const auto name = file.path().filename().string();
            if (!name.empty() && name.front() == '.') {
                continue;
            }
            bytes += std::filesystem::file_size(file.path(), ec);
        }
        // What the game files under the console, see switch_console_save.hpp.
        const auto console = entry.path() / "console";
        if (std::filesystem::is_directory(console, ec)) {
            for (const auto& file : std::filesystem::recursive_directory_iterator(console, ec)) {
                if (file.is_regular_file(ec)) {
                    bytes += std::filesystem::file_size(file.path(), ec);
                }
            }
        }
        if (bytes == 0) {
            continue;
        }
        std::string display = leaf;
        if (looks_like_title_id(leaf)) {
            const auto tid = normalize_switch_title_id(leaf);
            std::string title;
            if (const auto it = hints.by_stem.find(tid); it != hints.by_stem.end()) {
                title = it->second.second;
            } else if (meta != nullptr && meta->ready()) {
                if (const auto row = meta->resolve(tid, "switch")) {
                    title = row->display_name;
                }
            }
            if (title.empty()) {
                display = "Legacy Switch [" + tid + "]";
            } else {
                display = title + " [legacy " + tid + "]";
            }
        } else if (const auto it = hints.by_stem.find(to_lower(leaf)); it != hints.by_stem.end()) {
            display = it->second.second;
        } else if (meta != nullptr && meta->ready()) {
            if (const auto row = meta->resolve(leaf, "switch")) {
                display = row->display_name;
            } else {
                const auto folded = to_lower(fold_common_latin_accents(leaf));
                if (const auto row = meta->resolve(folded, "switch")) {
                    display = row->display_name;
                }
            }
        } else {
            const auto folded = to_lower(fold_common_latin_accents(leaf));
            if (const auto it = hints.by_stem.find(folded); it != hints.by_stem.end()) {
                display = it->second.second;
            }
        }
        out.push_back(SaveGameEntry{
            username,
            "switch",
            save_system_label("switch"),
            "switch:" + leaf,
            std::move(display),
            entry.path(),
            bytes,
        });
    }
}

void delete_switch_game_mirrors(
    const std::filesystem::path& user_dir,
    std::string_view title_or_leaf) {
    const auto leaf = std::string(title_or_leaf);
    const auto tid = looks_like_title_id(leaf) ? normalize_switch_title_id(leaf) : std::string{};

    // Catalog addon tree for stem-keyed saves.
    if (!tid.empty()) {
        // legacy title-id leaf — no addons dir by title id
    } else if (!leaf.empty()) {
        remove_path_best_effort(user_dir / "switch" / "addons" / leaf);
    }

    // Yuzu NAND title dirs (any case) — only when deleting a title-id leaf.
    const auto yuzu_save = user_dir / "yuzu" / "xdg-data" / "yuzu" / "nand" / "user" / "save";
    std::error_code ec;
    if (std::filesystem::is_directory(yuzu_save, ec) && !tid.empty()) {
        for (const auto& account : std::filesystem::directory_iterator(yuzu_save, ec)) {
            if (!account.is_directory(ec)) {
                continue;
            }
            for (const auto& user_hash : std::filesystem::directory_iterator(account.path(), ec)) {
                if (!user_hash.is_directory(ec)) {
                    continue;
                }
                for (const auto& title_dir : std::filesystem::directory_iterator(user_hash.path(), ec)) {
                    if (!title_dir.is_directory(ec)) {
                        continue;
                    }
                    if (normalize_switch_title_id(title_dir.path().filename().string()) == tid) {
                        remove_path_best_effort(title_dir.path());
                    }
                }
            }
        }
    }

    // Ryujinx BIS saves whose ExtraData title id matches — only for title-id deletes.
    // Stem deletes leave BIS alone (another stem may still use the same title id).
    const auto ryu_save = user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save";
    const auto ryu_meta = user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "saveMeta";
    if (std::filesystem::is_directory(ryu_save, ec) && !tid.empty()) {
        std::vector<std::filesystem::path> doomed;
        for (const auto& save_id : std::filesystem::directory_iterator(ryu_save, ec)) {
            if (!save_id.is_directory(ec)) {
                continue;
            }
            bool match = false;
            for (const char* name : {"ExtraData0", "ExtraData1"}) {
                const auto ed = save_id.path() / name;
                if (!std::filesystem::is_regular_file(ed, ec)) {
                    continue;
                }
                if (title_id_from_extra_data(ed) == tid) {
                    match = true;
                    break;
                }
            }
            if (match) {
                doomed.push_back(save_id.path());
            }
        }
        for (const auto& path : doomed) {
            remove_path_best_effort(ryu_meta / path.filename());
            remove_path_best_effort(path);
        }
    }
}

void delete_switch_game(
    const std::string&,
    const std::filesystem::path& user_dir,
    const std::string& rest) {
    remove_path_best_effort(user_dir / "switch" / "saves" / rest);
    delete_switch_game_mirrors(user_dir, rest);
}

void clear_switch_saves(
    const std::string&,
    const std::filesystem::path& user_dir) {
    remove_path_best_effort(user_dir / "switch" / "saves");
    remove_path_best_effort(
        user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save");
    remove_path_best_effort(
        user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "saveMeta");
    // Recreate empty save dirs so the next prepare/sync path stays healthy.
    std::error_code ec;
    std::filesystem::create_directories(user_dir / "switch" / "saves", ec);
    std::filesystem::create_directories(
        user_dir / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save", ec);
}

} // namespace

const SaveFormat kSwitchSaves{
    "switch",
    append_switch_entries,
    delete_switch_game,
    clear_switch_saves,
    harvest_ryujinx_title_aliases,
};

} // namespace archstreamer::saves
