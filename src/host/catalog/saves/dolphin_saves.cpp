#include "host/catalog/saves/dolphin_saves.hpp"

#include "host/catalog/saves/save_format.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace archstreamer::saves {

namespace {

/** Strip punctuation/spaces for compact stem matching (PokemonXD ↔ pokemon xd - …). */
std::string compact_stem_key(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (char ch : value) {
        const auto u = static_cast<unsigned char>(ch);
        if (std::isalnum(u)) {
            out.push_back(static_cast<char>(std::tolower(u)));
        }
    }
    return out;
}

} // namespace

std::vector<std::filesystem::path> dolphin_user_folders(const std::filesystem::path& user_dir) {
    return {user_dir / "saves" / "User", user_dir / "saves" / "dolphin-emu" / "User"};
}

std::optional<std::pair<std::string, std::string>> resolve_dolphin_title(
    std::string_view system_key,
    std::string_view game_code,
    std::string_view save_label,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    auto try_key = [&](std::string_view key) -> std::optional<std::pair<std::string, std::string>> {
        if (key.empty()) {
            return std::nullopt;
        }
        const auto lower = to_lower(std::string(key));
        if (const auto it = hints.by_stem.find(lower); it != hints.by_stem.end()) {
            if (it->second.first.empty() || it->second.first == system_key) {
                return it->second;
            }
        }
        if (meta != nullptr && meta->ready()) {
            if (auto row = meta->resolve(key, system_key)) {
                return std::pair{row->system_key, row->display_name};
            }
            if (auto row = meta->resolve(key, {})) {
                if (row->system_key == system_key) {
                    return std::pair{row->system_key, row->display_name};
                }
            }
        }
        return std::nullopt;
    };

    if (auto hit = try_key(game_code)) {
        return hit;
    }
    if (auto hit = try_key(save_label)) {
        return hit;
    }
    const auto compact = compact_stem_key(save_label);
    if (compact.size() >= 4) {
        for (const auto& [key, value] : hints.by_stem) {
            if (!value.first.empty() && value.first != system_key) {
                continue;
            }
            const auto key_c = compact_stem_key(key);
            if (key_c.rfind(compact, 0) == 0 || compact.rfind(key_c, 0) == 0) {
                return value;
            }
        }
    }
    return std::nullopt;
}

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

void append_dolphin_wii_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    const std::filesystem::path& user_dir,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    const auto title_root = user_dir / "saves" / "dolphin-emu" / "User" / "Wii" / "title";
    std::error_code ec;
    if (!std::filesystem::is_directory(title_root, ec)) {
        append_meta_system_entries(out, username, "wii", meta, {});
        return;
    }

    std::unordered_set<std::string> seen_catalog;
    for (const auto& high_entry : std::filesystem::directory_iterator(title_root, ec)) {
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
                username,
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
    append_meta_system_entries(out, username, "wii", meta, seen_catalog);
}

void delete_wii_game(
    const std::string& username,
    const std::filesystem::path& user_dir,
    const std::string& rest) {
    if (rest.rfind("id:", 0) == 0) {
        forget_played_game(username, rest.substr(3));
        return;
    }
    if (rest.rfind("title:", 0) == 0) {
        const auto rel = rest.substr(6); // high/low
        remove_path_best_effort(
            user_dir / "saves" / "dolphin-emu" / "User" / "Wii" / "title" / rel);
        return;
    }
    throw std::runtime_error("invalid wii game key");
}

// The files are removed per game; wiping the whole Wii tree would drop the console
// settings too. Only the played-games records are left.
void clear_wii_saves(
    const std::string& username,
    const std::filesystem::path&) {
    forget_played_system(username, "wii");
}

} // namespace

const SaveFormat kWiiSaves{
    "wii",
    append_dolphin_wii_entries,
    delete_wii_game,
    clear_wii_saves,
};

} // namespace archstreamer::saves
