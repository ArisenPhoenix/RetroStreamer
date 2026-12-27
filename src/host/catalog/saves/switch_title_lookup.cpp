// Which title id a session's Switch saves are filed under.
#include "host/catalog/saves/switch_saves.hpp"

#include "common/dlc_paths.hpp"
#include "common/m3m_playlist.hpp"
#include "host/catalog/saves/save_helpers.hpp"
#include "host/emulators/switch/switch_title_id.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <regex>
#include <string>
#include <system_error>
#include <vector>

namespace archstreamer::saves {
namespace {

std::string read_note(const std::filesystem::path& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

std::string title_id_from_u64(std::uint64_t value) {
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(value));
    return normalize_switch_title_id(buf);
}

std::string title_id_from_update_nsps_for_stem(std::string_view content_stem) {
    // Match UPD NSP names like: Pokemon Shield [01008DB008C2C800][v1.3.2][UPD].nsp
    // Application id ≈ patch id with bit 0x800 cleared.
    // Hosted stems are edge-clean: bare title or "Title (1.3.2)".
    const auto stem_l = to_lower(std::string(content_stem));
    std::string base_name = stem_l;
    static const std::regex paren_suffix(R"(\s+\([^)]*\)\s*$)");
    base_name = std::regex_replace(base_name, paren_suffix, "");
    while (!base_name.empty() && base_name.back() == ' ') {
        base_name.pop_back();
    }
    if (base_name.size() < 3) {
        base_name = stem_l;
    }

    const auto updates = legacy_switch_updates_directory();
    const auto dlc_switch = resolve_dlc_root() / dlc_system_folder_name("switch");
    std::vector<std::filesystem::path> roots{dlc_switch, updates};
    if (const char* env = std::getenv("ARCHSTREAMER_SWITCH_UPDATES");
        env != nullptr && *env != '\0') {
        roots.insert(roots.begin(), std::filesystem::path(env));
    }

    static const std::regex tid_re(R"(\[([0-9A-Fa-f]{16})\])");
    for (const auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::is_directory(root, ec)) {
            continue;
        }
        // Flat legacy folder + nested DLC/Switch/<stem>/*.nsp
        const auto scan = [&](const std::filesystem::path& dir) {
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                if (!entry.is_regular_file()) {
                    continue;
                }
                const auto name = entry.path().filename().string();
                const auto name_l = to_lower(name);
                if (name_l.find("[upd]") == std::string::npos &&
                    name_l.find("][upd]") == std::string::npos) {
                    if (name_l.find("upd]") == std::string::npos) {
                        continue;
                    }
                }
                if (name_l.find(base_name) == std::string::npos) {
                    continue;
                }
                std::smatch match;
                if (!std::regex_search(name, match, tid_re) || match.size() < 2) {
                    continue;
                }
                auto patch = normalize_switch_title_id(match[1].str());
                if (!looks_like_switch_title_id(patch)) {
                    continue;
                }
                std::uint64_t value = 0;
                for (char ch : patch) {
                    value <<= 4;
                    if (ch >= '0' && ch <= '9') {
                        value |= static_cast<std::uint64_t>(ch - '0');
                    } else {
                        value |= static_cast<std::uint64_t>(10 + ch - 'a');
                    }
                }
                value &= ~0x800ull;
                return title_id_from_u64(value);
            }
            return std::string{};
        };

        if (auto tid = scan(root); !tid.empty()) {
            return tid;
        }
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (!entry.is_directory()) {
                continue;
            }
            if (auto tid = scan(entry.path()); !tid.empty()) {
                return tid;
            }
        }
    }
    return {};
}

} // namespace

std::string read_entry_title_id(const std::filesystem::path& entry) {
    for (const char* name : {".title_id", ".claimed_from_title_id"}) {
        if (const auto value = read_note(entry / name); looks_like_switch_title_id(value)) {
            return normalize_switch_title_id(value);
        }
    }
    return {};
}

void write_entry_title_id(const std::filesystem::path& entry, std::string_view title_id) {
    if (!looks_like_switch_title_id(title_id)) {
        return;
    }
    std::error_code ec;
    std::filesystem::create_directories(entry, ec);
    std::ofstream(entry / ".title_id", std::ios::trunc) << normalize_switch_title_id(title_id) << '\n';
}

std::filesystem::path switch_m3m_map_for_title(const std::filesystem::path& content_path) {
    if (content_path.empty()) {
        return {};
    }
    std::error_code ec;
    const auto ext = to_lower(content_path.extension().string());
    if (ext == ".m3m" && std::filesystem::is_regular_file(content_path, ec) && !ec) {
        return content_path;
    }
    const auto sibling =
        content_path.parent_path() / (content_path.stem().string() + ".m3m");
    if (std::filesystem::is_regular_file(sibling, ec) && !ec) {
        return sibling;
    }
    return {};
}

std::string resolve_switch_title_id(
    const SaveUser& user,
    std::string_view content_stem,
    const std::filesystem::path& content_path,
    bool uses_m3m_map) {
    if (content_stem.empty()) {
        return {};
    }
    const auto stem_dir = switch_entry_directory(user, content_stem);
    const auto m3m_path = switch_m3m_map_for_title(content_path);
    const bool m3m = uses_m3m_map || !m3m_path.empty();

    if (!m3m) {
        // Bare catalog title: the stem is identity. Nintendo id is only a
        // cache from a previous session of this same stem — never leftover BIS.
        return read_entry_title_id(stem_dir);
    }

    if (!m3m_path.empty()) {
        if (const auto parsed = parse_m3m_playlist(m3m_path); parsed.has_value()) {
            const auto tid = normalize_switch_title_id(parsed->title_id);
            if (looks_like_switch_title_id(tid)) {
                write_entry_title_id(stem_dir, tid);
                return tid;
            }
        }
    }

    if (auto tid = read_entry_title_id(stem_dir); !tid.empty()) {
        return tid;
    }
    if (auto tid = title_id_from_update_nsps_for_stem(content_stem); !tid.empty()) {
        write_entry_title_id(stem_dir, tid);
        return tid;
    }
    return {};
}

} // namespace archstreamer::saves
