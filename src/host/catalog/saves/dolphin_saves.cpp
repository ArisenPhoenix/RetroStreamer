#include "host/catalog/saves/dolphin_saves.hpp"

#include "host/catalog/saves/save_helpers.hpp"

#include "host/catalog/game_meta_store.hpp"

#include <cctype>
#include <optional>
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

} // namespace archstreamer::saves
