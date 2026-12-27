#include "host/catalog/saves/dolphin_saves.hpp"

#include "host/catalog/saves/save_helpers.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <fstream>
#include <optional>
#include <unordered_map>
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

/** The four letters a GameCube or Wii disc has for its game, or empty if it cannot be read. */
std::string disc_game_code(const std::filesystem::path& image) {
    std::ifstream in(image, std::ios::binary);
    std::string head(0x60, '\0');
    if (!in.read(head.data(), static_cast<std::streamsize>(head.size()))) {
        return {};
    }
    // Where the disc itself starts: the other formats have a header of their own first.
    std::streamoff start = 0;
    if (head.starts_with("RVZ\x01") || head.starts_with("WIA\x01")) {
        start = 0x58;
    } else if (head.starts_with("WBFS")) {
        const auto sector_shift = static_cast<unsigned char>(head[8]);
        if (sector_shift < 9 || sector_shift > 16) {
            return {};
        }
        start = std::streamoff{1} << sector_shift;
    }
    std::string disc(0x20, '\0');
    if (!in.seekg(start) || !in.read(disc.data(), static_cast<std::streamsize>(disc.size()))) {
        return {};
    }
    if (disc.compare(0x1c, 4, "\xc2\x33\x9f\x3d") != 0 && disc.compare(0x18, 4, "\x5d\x1c\x9e\xa3") != 0) {
        return {};
    }
    return to_lower(disc.substr(0, 4));
}

/** Read the codes off the discs in the catalog. One that two entries share tells nothing. */
void learn_disc_codes(GameMetaStore& meta, std::string_view system_key) {
    std::unordered_map<std::string, std::vector<std::string>> games_by_code;
    for (const auto& game : meta.list_games()) {
        if (game.system_key == system_key && !game.content_path.empty()) {
            if (auto code = disc_game_code(game.content_path); !code.empty()) {
                games_by_code[std::move(code)].push_back(game.game_id);
            }
        }
    }
    for (const auto& [code, games] : games_by_code) {
        if (games.size() == 1) {
            (void)meta.upsert_alias(game_meta_alias::kSerial, code, system_key, games.front());
        }
    }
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
    // The name inside a save is up to the game; the code on the disc is certain.
    if (meta != nullptr && meta->ready()) {
        learn_disc_codes(*meta, system_key);
        if (auto hit = try_key(game_code)) {
            return hit;
        }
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

} // namespace archstreamer::saves
