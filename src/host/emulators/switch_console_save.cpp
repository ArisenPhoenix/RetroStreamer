#include "host/emulators/switch_console_save.hpp"

#include "host/emulators/switch_save_share.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <system_error>

namespace archstreamer {
namespace {

namespace fs = std::filesystem;

/** Byte 0x20 of ExtraData: 1 is an account save, 3 a console ("device") one. */
constexpr std::size_t kSaveTypeOffset = 0x20;
constexpr unsigned char kConsoleSaveType = 3;

struct FileStamp {
    std::uintmax_t size = 0;
    fs::file_time_type time{};

    bool operator==(const FileStamp&) const = default;
};

/** Every file below a save directory, by relative path. */
using SaveTree = std::map<fs::path, FileStamp>;

/** nullopt when the directory could not be read to the end. */
std::optional<SaveTree> read_tree(const fs::path& root) {
    SaveTree tree;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return ec ? std::nullopt : std::optional{tree};
    }
    fs::recursive_directory_iterator it(root, ec);
    for (; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) {
            continue;
        }
        FileStamp stamp;
        stamp.size = it->file_size(ec);
        if (!ec) {
            stamp.time = it->last_write_time(ec);
        }
        if (ec) {
            break;
        }
        tree.emplace(it->path().lexically_relative(root), stamp);
    }
    return ec ? std::nullopt : std::optional{tree};
}

fs::file_time_type newest_file(const SaveTree& tree) {
    auto newest = fs::file_time_type::min();
    for (const auto& [path, stamp] : tree) {
        newest = std::max(newest, stamp.time);
    }
    return newest;
}

fs::path sibling(const fs::path& directory, std::string_view suffix) {
    return directory.parent_path() / ("." + directory.filename().string() + std::string(suffix));
}

/** Finish a replace_tree that was cut off between its two renames. */
void recover_tree(const fs::path& directory) {
    std::error_code ec;
    const auto previous = sibling(directory, ".previous");
    if (!fs::exists(directory, ec) && !ec && fs::exists(previous, ec) && !ec) {
        fs::rename(previous, directory, ec);
    }
}

/** Make to an exact copy of from. On failure to keeps what it had. */
bool replace_tree(const fs::path& from, const SaveTree& files, const fs::path& to) {
    const auto incoming = sibling(to, ".incoming");
    const auto previous = sibling(to, ".previous");
    std::error_code ec;
    fs::remove_all(incoming, ec);
    fs::create_directories(incoming, ec);
    for (const auto& [path, stamp] : files) {
        if (ec) {
            break;
        }
        const auto copy = incoming / path;
        fs::create_directories(copy.parent_path(), ec);
        if (!ec) {
            fs::copy_file(from / path, copy, ec);
        }
        if (!ec) {
            fs::last_write_time(copy, stamp.time, ec);
        }
    }
    // Also notices a save that was written to while it was being copied.
    if (!ec && (read_tree(incoming) != files || read_tree(from) != files)) {
        ec = std::make_error_code(std::errc::io_error);
    }
    if (!ec) {
        fs::remove_all(previous, ec);
    }
    if (!ec && fs::exists(to, ec) && !ec) {
        fs::rename(to, previous, ec);
    }
    if (!ec) {
        fs::rename(incoming, to, ec);
        if (ec) {
            recover_tree(to);
        }
    }
    std::error_code ignored;
    if (ec) {
        std::cerr << "switch console save: could not copy " << from << " to " << to
                  << ": " << ec.message() << '\n';
        fs::remove_all(incoming, ignored);
        return false;
    }
    fs::remove_all(previous, ignored);
    return true;
}

/** The save directory Ryujinx made for this title's console save, or empty. */
fs::path find_live_save(const SaveProfile& profile, const std::string& title_id) {
    const auto saves =
        profile.user_directory / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save";
    std::error_code ec;
    for (fs::directory_iterator it(saves, ec); !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        std::ifstream in(it->path() / "ExtraData0", std::ios::binary);
        std::array<unsigned char, kSaveTypeOffset + 1> bytes{};
        if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())
            || bytes[kSaveTypeOffset] != kConsoleSaveType) {
            continue;
        }
        std::uint64_t title = 0;
        for (int i = 7; i >= 0; --i) {
            title = (title << 8) | bytes[static_cast<std::size_t>(i)];
        }
        char text[17];
        std::snprintf(text, sizeof(text), "%016llx", static_cast<unsigned long long>(title));
        if (title_id == text) {
            return it->path();
        }
    }
    return {};
}

/** Names the catalog entry whose copy the live save was last level with. */
fs::path owner_file(const SaveProfile& profile, const std::string& title_id) {
    return profile.user_directory / "switch" / "saves" / (".console_owner." + title_id);
}

std::string read_owner(const SaveProfile& profile, const std::string& title_id) {
    std::ifstream in(owner_file(profile, title_id));
    std::string stem;
    std::getline(in, stem);
    return stem;
}

void write_owner(const SaveProfile& profile, const std::string& title_id, std::string_view stem) {
    std::ofstream(owner_file(profile, title_id), std::ios::trunc) << stem << '\n';
}

/**
 * Ryujinx commits to "0" and works in "1", which it refills from "0" when the game
 * starts. "1" can be half written, so only "0" is ever read.
 */
fs::path committed(const fs::path& live) {
    return live / "0";
}

bool copy_live_to_entry(
    const SaveProfile& profile,
    const std::string& title_id,
    const fs::path& live,
    const SaveTree& files,
    std::string_view stem) {
    if (!replace_tree(committed(live), files, switch_console_save_directory(profile, stem))) {
        return false;
    }
    write_owner(profile, title_id, stem);
    std::cout << "switch console save: copied to \"" << stem << "\" (" << files.size()
              << " file(s))\n";
    return true;
}

} // namespace

fs::path switch_console_save_directory(const SaveProfile& profile, std::string_view content_stem) {
    return canonical_catalog_switch_save_directory(profile, content_stem) / "console";
}

void sync_switch_console_save_for_launch(
    const SaveProfile& profile,
    std::string_view content_stem,
    std::string_view title_id) {
    const auto tid = normalize_switch_title_id(title_id);
    if (content_stem.empty() || tid.empty()) {
        return;
    }
    std::error_code ec;
    const auto live = find_live_save(profile, tid);
    if (live.empty()) {
        // The game is about to make a new one, which must not pass for the entry's.
        fs::remove(owner_file(profile, tid), ec);
        return;
    }
    recover_tree(committed(live));
    if (fs::is_symlink(committed(live), ec) || !fs::is_directory(committed(live), ec)) {
        return; // Without "0" Ryujinx was cut off mid-commit; it finishes that itself.
    }
    const auto live_files = read_tree(committed(live));
    if (!live_files) {
        std::cerr << "switch console save: could not read " << committed(live) << '\n';
        return;
    }

    const auto entry = switch_console_save_directory(profile, content_stem);
    recover_tree(entry);
    const auto owner = read_owner(profile, tid);

    // First, bring progress that is only in the live save to where it belongs.
    bool live_is_kept = false;
    if (!live_files->empty()) {
        const auto keeper = owner.empty() ? std::string(content_stem) : owner;
        const auto keeper_dir = switch_console_save_directory(profile, keeper);
        recover_tree(keeper_dir);
        const auto kept = read_tree(keeper_dir);
        if (!kept) {
            return;
        }
        // An owner without the directory had its save deleted: do not bring it back.
        const bool wanted = owner.empty() ? kept->empty() : fs::is_directory(keeper_dir, ec);
        live_is_kept = *kept == *live_files;
        if (!live_is_kept && wanted && newest_file(*live_files) > newest_file(*kept)) {
            if (!copy_live_to_entry(profile, tid, live, *live_files, keeper)) {
                return;
            }
            live_is_kept = true;
        }
    }

    const auto entry_files = read_tree(entry);
    if (!entry_files) {
        return;
    }
    const auto backup =
        profile.user_directory / "switch" / "saves" / ".prelaunch" / std::string(content_stem);
    if (!entry_files->empty()) {
        fs::create_directories(backup, ec);
        (void)replace_tree(entry, *entry_files, backup / "console");
    }
    if (*entry_files != *live_files) {
        if (!live_is_kept && !live_files->empty()) {
            fs::create_directories(backup, ec);
            if (!replace_tree(committed(live), *live_files, backup / "console-replaced")) {
                return;
            }
        }
        if (!replace_tree(entry, *entry_files, committed(live))
            || !replace_tree(entry, *entry_files, live / "1")) {
            return;
        }
        std::cout << "switch console save: launch \"" << content_stem << "\" with "
                  << entry_files->size() << " file(s)\n";
    }
    fs::create_directories(entry, ec);
    write_owner(profile, tid, content_stem);
}

void sync_switch_console_save_after_exit(
    const SaveProfile& profile,
    std::string_view content_stem,
    std::string_view title_id) {
    const auto tid = normalize_switch_title_id(title_id);
    if (content_stem.empty() || tid.empty()) {
        return;
    }
    const auto live = find_live_save(profile, tid);
    std::error_code ec;
    if (live.empty() || fs::is_symlink(committed(live), ec)) {
        return;
    }
    const auto entry = switch_console_save_directory(profile, content_stem);
    recover_tree(entry);
    const auto live_files = read_tree(committed(live));
    const auto entry_files = read_tree(entry);
    if (!live_files || !entry_files || live_files->empty() || *live_files == *entry_files) {
        return;
    }
    const auto owner = read_owner(profile, tid);
    if (owner.empty() ? !entry_files->empty() : owner != content_stem) {
        std::cerr << "switch console save: the live save is not the one of \"" << content_stem
                  << "\"; its copy is left alone\n";
        return;
    }
    if (newest_file(*live_files) > newest_file(*entry_files)) {
        (void)copy_live_to_entry(profile, tid, live, *live_files, content_stem);
    }
}

} // namespace archstreamer
