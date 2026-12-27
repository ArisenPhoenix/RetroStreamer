#pragma once

#include <algorithm>
#include <filesystem>
#include <string>
#include <system_error>

namespace archstreamer {

/** Sibling of Games/Art/Meta: <rom_root.parent>/Backups (e.g. ROMS/Games → ROMS/Backups). */
inline std::filesystem::path default_backup_root_for(const std::filesystem::path& rom_root) {
    const auto root = rom_root.has_filename() ? rom_root : rom_root.parent_path();
    return root.parent_path() / "Backups";
}

/** Why originals cannot be kept in this folder, or empty. The folder need not exist yet. */
inline std::string backup_root_problem(
    const std::filesystem::path& backup_root,
    const std::filesystem::path& rom_root) {
    if (!backup_root.is_absolute()) {
        return "The backups folder needs a full path.";
    }
    const auto resolved = [](const std::filesystem::path& path) {
        std::error_code ec;
        auto real = std::filesystem::weakly_canonical(path, ec);
        real = ec ? path.lexically_normal() : real;
        return real.has_filename() ? real : real.parent_path();
    };
    const auto backup = resolved(backup_root);
    const auto games = resolved(rom_root);
    if (std::mismatch(games.begin(), games.end(), backup.begin(), backup.end()).first == games.end()) {
        return "The backups folder must be outside the Games folder, "
               "or the catalog could list the originals too.";
    }
    std::error_code ec;
    if (std::filesystem::exists(backup, ec) && !std::filesystem::is_directory(backup, ec)) {
        return "The backups folder is a file: " + backup.string();
    }
    return {};
}

} // namespace archstreamer
