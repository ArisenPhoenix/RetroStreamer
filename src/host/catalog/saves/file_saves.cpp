#include "host/catalog/saves/save_format.hpp"
#include "host/catalog/saves/save_store.hpp"

#include "common/game_identity.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_meta_store.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace archstreamer::saves {

namespace {

bool save_extension(std::string_view ext) {
    static const std::unordered_set<std::string> kExts{
        "srm", "sav", "dsv", "rtc", "mcd", "ldci", "raw", "eep", "fla", "sra"};
    return kExts.contains(std::string(ext));
}

std::string infer_system_from_parent(std::string_view parent) {
    const auto lower = to_lower(std::string(parent));
    if (lower == "gambatte" || lower == "sameboy" || lower == "doublecherrygb") {
        return "gb-gbc";
    }
    if (lower == "bsnes" || lower == "snes9x" || lower.find("snes") != std::string::npos) {
        return "snes";
    }
    if (lower == "dolphin-emu" || lower == "dolphin") {
        return "gamecube";
    }
    if (lower == "citra") {
        return "3ds";
    }
    if (lower == "melonds" || lower == "desmume") {
        return "nds";
    }
    if (lower == "ppsspp") {
        return "psp";
    }
    if (lower == "mupen64plus" || lower.find("n64") != std::string::npos) {
        return "n64";
    }
    return {};
}

std::string infer_system_from_extension(std::string_view ext) {
    if (ext == "dsv") {
        return "nds";
    }
    if (ext == "mcd") {
        return "ps1";
    }
    if (ext == "rtc") {
        return "gb-gbc";
    }
    if (ext == "raw") {
        return "gamecube";
    }
    if (ext == "sav") {
        return "nds"; // melonDS / common cartridge; catalog hints refine this
    }
    if (ext == "srm") {
        return "other";
    }
    return "other";
}

std::pair<std::string, std::string> resolve_file_labels(
    const std::filesystem::path& relative,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    const auto raw_stem = relative.stem().string();
    const auto stem = to_lower(raw_stem);
    const auto folded = to_lower(fold_common_latin_accents(raw_stem));
    const auto base = save_match_base_name(raw_stem);

    auto from_hints = [&](const std::string& key) -> std::optional<std::pair<std::string, std::string>> {
        if (key.empty()) {
            return std::nullopt;
        }
        if (const auto it = hints.by_stem.find(key); it != hints.by_stem.end()) {
            return it->second;
        }
        return std::nullopt;
    };
    auto from_meta = [&](const std::string& key) -> std::optional<std::pair<std::string, std::string>> {
        if (key.empty() || meta == nullptr || !meta->ready()) {
            return std::nullopt;
        }
        if (auto row = meta->resolve(key, {})) {
            return std::pair{row->system_key, row->display_name};
        }
        return std::nullopt;
    };
    auto try_key = [&](const std::string& key) -> std::optional<std::pair<std::string, std::string>> {
        if (auto hit = from_hints(key)) {
            return hit;
        }
        return from_meta(key);
    };

    if (auto hit = try_key(stem)) {
        return *hit;
    }
    if (folded != stem) {
        if (auto hit = try_key(folded)) {
            return *hit;
        }
    }
    if (!base.empty() && base != stem && base != folded) {
        if (auto hit = try_key(base)) {
            return *hit;
        }
    }

    // Prefix fallback: "pokemon ruby" → "pokemon ruby (usa, europe) (rev 2)".
    if (!base.empty()) {
        const auto paren = base + " (";
        const auto version = base + " version";
        for (const auto& [key, value] : hints.by_stem) {
            if (key == base || key.rfind(paren, 0) == 0 || key.rfind(version, 0) == 0) {
                return value;
            }
        }
    }

    // Last resort: layout/extension heuristics (not title inventing from aliases).
    const auto parent = relative.parent_path().filename().string();
    if (auto from_parent = infer_system_from_parent(parent); !from_parent.empty()) {
        return {from_parent, sanitize_game_display_name(raw_stem)};
    }
    auto ext = relative.extension().string();
    if (!ext.empty() && ext.front() == '.') {
        ext.erase(ext.begin());
    }
    return {infer_system_from_extension(to_lower(ext)), sanitize_game_display_name(raw_stem)};
}

/** Attach catalog id + stem-mismatch flags for RetroArch-style file saves. */
void annotate_file_save_catalog(
    SaveGameEntry& entry,
    std::string_view disk_stem,
    GameMetaStore* meta) {
    if (meta == nullptr || !meta->ready() || disk_stem.empty()) {
        return;
    }

    auto apply_row = [&](const GameMetaRecord& row, bool exact_stem_ok) {
        entry.catalog_game_id = row.game_id;
        entry.system_key = normalize_save_browser_system_key(
            row.system_key.empty() ? entry.system_key : row.system_key);
        entry.system_label = save_system_label(entry.system_key);
        if (exact_stem_ok) {
            entry.display_name =
                row.display_name.empty() ? entry.display_name : row.display_name;
            entry.save_stem_mismatch = false;
            entry.expected_save_stem.clear();
            return;
        }
        entry.save_stem_mismatch = true;
        entry.expected_save_stem = catalog_save_stem_for(row.display_name, row.version);
        // Keep the on-disk stem visible so the bad name is obvious in Users.
        if (entry.display_name.empty()) {
            entry.display_name = std::string(disk_stem);
        }
    };

    if (auto row = meta->resolve(disk_stem, entry.system_key)) {
        const bool ok = catalog_save_stem_matches(disk_stem, row->display_name, row->version);
        apply_row(*row, ok);
        return;
    }
    if (auto row = meta->resolve(disk_stem, {})) {
        const bool ok = catalog_save_stem_matches(disk_stem, row->display_name, row->version);
        apply_row(*row, ok);
        return;
    }

    // Near-miss intent only (e.g. "Title v1.1" → "Title (1.1)") — never accept as OK.
    const auto intent = catalog_normalize_save_stem_intent(disk_stem);
    if (intent != disk_stem) {
        if (auto row = meta->resolve(intent, entry.system_key)) {
            apply_row(*row, false);
            return;
        }
        if (auto row = meta->resolve(intent, {})) {
            apply_row(*row, false);
            return;
        }
        const auto intent_l = to_lower(intent);
        if (intent_l != to_lower(std::string(disk_stem))) {
            if (auto row = meta->resolve(intent_l, entry.system_key)) {
                apply_row(*row, false);
                return;
            }
            if (auto row = meta->resolve(intent_l, {})) {
                apply_row(*row, false);
                return;
            }
        }
    }
}

void append_file_entries(
    std::vector<SaveGameEntry>& out,
    const std::string& username,
    const std::filesystem::path& user_dir,
    const SaveNameHints& hints,
    GameMetaStore* meta) {
    const auto saves = user_dir / "saves";
    std::error_code ec;
    if (!std::filesystem::is_directory(saves, ec)) {
        return;
    }

    // Group by relative stem so .srm+.rtc+.sav collapse to one row.
    struct Group {
        std::filesystem::path primary;
        std::string relative_key;
        std::uint64_t bytes = 0;
        std::string system_key;
        std::string display;
    };
    std::unordered_map<std::string, Group> groups;

    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             saves, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        auto ext = entry.path().extension().string();
        if (!ext.empty() && ext.front() == '.') {
            ext.erase(ext.begin());
        }
        const auto ext_l = to_lower(ext);
        if (!save_extension(ext_l)) {
            continue;
        }
        const auto rel = std::filesystem::relative(entry.path(), saves, ec);
        if (ec) {
            continue;
        }
        // Dolphin GC/Wii trees are handled by dedicated appenders (skip SRAM.raw etc.).
        {
            bool under_dolphin = false;
            for (const auto& part : rel) {
                const auto name = to_lower(part.string());
                if (name == "dolphin-emu" || name == "dolphin") {
                    under_dolphin = true;
                    break;
                }
            }
            if (under_dolphin) {
                continue;
            }
        }
        const auto group_key = to_lower(rel.parent_path().string()) + "|" + to_lower(rel.stem().string());
        auto labels = resolve_file_labels(rel, hints, meta);
        auto& group = groups[group_key];
        group.bytes += directory_bytes(entry.path());
        if (group.primary.empty() || ext_l == "srm" || ext_l == "sav" || ext_l == "dsv") {
            group.primary = entry.path();
            group.relative_key = rel.generic_string();
            group.system_key = normalize_save_browser_system_key(labels.first);
            group.display = labels.second;
        }
    }

    for (auto& [_, group] : groups) {
        if (group.bytes == 0 || group.relative_key.empty()) {
            continue;
        }
        SaveGameEntry entry{
            username,
            group.system_key,
            save_system_label(group.system_key),
            "file:" + group.relative_key,
            group.display,
            group.primary,
            group.bytes,
        };
        annotate_file_save_catalog(entry, group.primary.stem().string(), meta);
        out.push_back(std::move(entry));
    }
}

void delete_file_game(
    const std::filesystem::path& user_dir,
    const std::string& relative_key) {
    const auto saves = user_dir / "saves";
    const auto primary = saves / std::filesystem::path(relative_key);
    const auto stem = primary.stem().string();
    const auto parent = primary.parent_path();
    std::error_code ec;
    if (std::filesystem::is_directory(parent, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(parent, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            if (entry.path().stem() == stem) {
                remove_path_best_effort(entry.path());
            }
        }
    } else {
        remove_path_best_effort(primary);
    }

    // Its RetroArch states, flat under states/: ".state", ".state1", ".state.auto" and their
    // ".png" previews. Matching the name alone would also take "Title II" along with "Title".
    const auto state_prefix = stem + ".state";
    const auto states = user_dir / "states";
    if (std::filesystem::is_directory(states, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator(states, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const auto name = entry.path().filename().string();
            if (name.rfind(state_prefix, 0) == 0) {
                remove_path_best_effort(entry.path());
            }
        }
    }
}

/** What the emulator reads and writes for this game: saves flat, and RetroArch's states. */
std::vector<std::filesystem::path> files_of_stem(
    const std::filesystem::path& user_dir,
    const std::string& stem) {
    const auto wanted = to_lower(stem);
    std::vector<std::filesystem::path> found;
    std::error_code ec;
    for (const char* folder : {"saves", "states"}) {
        for (const auto& entry : std::filesystem::directory_iterator(user_dir / folder, ec)) {
            if (!entry.is_regular_file(ec)) {
                continue;
            }
            const auto name = to_lower(entry.path().filename().string());
            // ".state.auto" and ".state.png" have two endings.
            if (to_lower(entry.path().stem().string()) == wanted
                || (folder == std::string_view("states") && name.rfind(wanted + ".state", 0) == 0)) {
                found.push_back(entry.path());
            }
        }
    }
    // When two only differ in capitals, the one the emulator uses comes first.
    std::stable_partition(found.begin(), found.end(), [&](const auto& path) {
        return path.filename().string().rfind(stem, 0) == 0;
    });
    return found;
}

/** Cartridges whose .sav from elsewhere has the same bytes as RetroArch's .srm. */
bool sav_is_srm(std::string_view system_key) {
    return system_key == "gba" || system_key == "gb" || system_key == "gbc";
}

/** Nothing was ever saved: the file is empty, or one value all through. */
bool blank_save(const std::string& bytes) {
    return bytes.find_first_not_of(bytes.empty() ? '\0' : bytes.front()) == std::string::npos;
}

std::string read_save(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

/**
 * RetroArch and melonDS: save files named after the ROM, in <user>/saves. The key is
 * the path of one of them below that folder.
 */
class FileSaves final : public SaveStore {
public:
    std::string_view kind() const override { return "file"; }

    void list(
        std::vector<SaveGameEntry>& out,
        const SaveUser& user,
        const SaveNameHints& hints,
        GameMetaStore* meta) const override {
        append_file_entries(out, user.name, user.directory, hints, meta);
    }

    std::vector<std::filesystem::path> find(const SaveUser& user, const std::string& stem) const override {
        return files_of_stem(user.directory, stem);
    }

    void remove(const SaveUser& user, const std::string& key) const override {
        delete_file_game(user.directory, key);
    }

    /** Saves from other emulators end in .sav. Use one when there is no .srm, or a blank one. */
    void before_launch(const SaveUser& user, const SaveLaunch& launch) const override {
        if (launch.stem.empty() || !sav_is_srm(launch.system_key)) {
            return;
        }
        const auto saves = user.directory / "saves";
        const auto sav = saves / (launch.stem + ".sav");
        const auto srm = saves / (launch.stem + ".srm");
        std::error_code ec;
        if (!std::filesystem::is_regular_file(sav, ec) || blank_save(read_save(sav))) {
            return;
        }
        const auto status = std::filesystem::status(srm, ec);
        if (std::filesystem::exists(status)) {
            std::ifstream readable(srm, std::ios::binary);
            if (!std::filesystem::is_regular_file(status) || !readable || !blank_save(read_save(srm))) {
                return;
            }
        } else if (status.type() != std::filesystem::file_type::not_found) {
            return;
        }
        // Complete before it gets the name, so a full disk cannot leave half a save.
        const auto part = saves / (launch.stem + ".srm.part");
        std::filesystem::copy_file(sav, part, std::filesystem::copy_options::overwrite_existing, ec);
        if (!ec) {
            std::filesystem::rename(part, srm, ec);
        }
        if (ec) {
            std::cerr << "saves: could not use " << sav << ": " << ec.message() << '\n';
            remove_path_best_effort(part);
            return;
        }
        std::cout << "saves: no " << srm.filename() << " with a save in it, copied " << sav.filename() << '\n';
    }
};

} // namespace

const SaveStore& file_saves() {
    static const FileSaves store;
    return store;
}

} // namespace archstreamer::saves
