// Moving Switch saves between catalog entries and the emulators.
#include "host/catalog/saves/switch_saves.hpp"

#include "host/catalog/saves/save_tree.hpp"
#include "host/emulators/switch/switch_title_id.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <optional>
#include <set>
#include <string>
#include <system_error>

namespace archstreamer::saves {
namespace {

namespace fs = std::filesystem;

/** Names the folders of an entry that belong to its account save, one per line. */
constexpr const char* kSaveFolders = ".save_folders";
constexpr const char* kLaunchStamp = ".launch_stamp";
constexpr const char* kClaimedFromTitleId = ".claimed_from_title_id";
constexpr const char* kClaimedByStem = ".claimed_by_stem";

/** A title can have a save of each kind. They are kept apart but handled alike. */
struct Part {
    const char* name;
    /** Byte 0x20 of Ryujinx's ExtraData. */
    unsigned char type;
    /** First byte of the user id in it. */
    unsigned char account;
};
constexpr Part kAccount{"account", 1, 1};
constexpr Part kConsole{"console", 3, 0};

bool is_account(const Part& part) {
    return part.type == kAccount.type;
}

std::string first_line(const fs::path& path) {
    std::ifstream in(path);
    std::string line;
    std::getline(in, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) {
        line.pop_back();
    }
    return line;
}

void write_line(const fs::path& path, std::string_view line) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream(path, std::ios::trunc) << line << '\n';
}

// ---- The entry's copy ----

std::set<std::string> read_save_folders(const fs::path& entry) {
    std::ifstream in(entry / kSaveFolders);
    std::set<std::string> folders;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) {
            folders.insert(line);
        }
    }
    return folders;
}

void write_save_folders(const fs::path& entry, const std::set<std::string>& folders) {
    std::ofstream out(entry / kSaveFolders, std::ios::trunc);
    for (const auto& folder : folders) {
        out << folder << '\n';
    }
}

std::set<std::string> folders_of(const SaveTree& files) {
    std::set<std::string> folders;
    for (const auto& [path, stamp] : files) {
        if (path.has_parent_path()) {
            folders.insert(path.begin()->string());
        }
    }
    return folders;
}

std::optional<SaveTree> read_account_save(const fs::path& entry) {
    SaveTree files;
    std::error_code ec;
    if (!fs::exists(entry, ec)) {
        return ec ? std::nullopt : std::optional{files};
    }
    for (fs::directory_iterator it(entry, ec); !ec && it != fs::directory_iterator{}; it.increment(ec)) {
        const auto name = it->path().filename();
        if (it->is_regular_file(ec) && name.string().front() != '.') {
            files.emplace(name, FileStamp{it->file_size(ec), it->last_write_time(ec)});
        }
    }
    if (ec) {
        return std::nullopt;
    }
    for (const auto& folder : read_save_folders(entry)) {
        const auto below = read_tree(entry / folder);
        if (!below) {
            return std::nullopt;
        }
        for (const auto& [path, stamp] : *below) {
            files.emplace(folder / path, stamp);
        }
    }
    return files;
}

void recover_entry(const Part& part, const fs::path& entry) {
    is_account(part) ? recover_files(entry) : recover_tree(entry / part.name);
}

std::optional<SaveTree> read_entry(const Part& part, const fs::path& entry) {
    return is_account(part) ? read_account_save(entry) : read_tree(entry / part.name);
}

fs::path entry_files_root(const Part& part, const fs::path& entry) {
    return is_account(part) ? entry : entry / part.name;
}

bool write_entry(const Part& part, const fs::path& from, const SaveTree& files, const fs::path& entry) {
    if (!is_account(part)) {
        return replace_tree(from, files, entry / part.name);
    }
    const auto old_files = read_account_save(entry);
    if (!old_files) {
        return false;
    }
    // Both lists first: cut off half-way, everything is still known to be a save.
    auto both = folders_of(files);
    both.merge(folders_of(*old_files));
    std::error_code ec;
    fs::create_directories(entry, ec);
    write_save_folders(entry, both);
    if (!replace_files(from, files, entry, *old_files)) {
        return false;
    }
    write_save_folders(entry, folders_of(files));
    return true;
}

// ---- Ryujinx's copy ----

fs::path live_saves_directory(const SaveUser& user) {
    return user.directory / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save";
}

/** The directory Ryujinx made for this title's save, or empty. */
fs::path find_live(const SaveUser& user, const Part& part, const std::string& title_id) {
    std::error_code ec;
    for (fs::directory_iterator it(live_saves_directory(user), ec);
         !ec && it != fs::directory_iterator{};
         it.increment(ec)) {
        std::ifstream in(it->path() / "ExtraData0", std::ios::binary);
        std::array<unsigned char, 0x21> bytes{};
        if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())
            || bytes[0x20] != part.type || bytes[8] != part.account) {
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

/**
 * Ryujinx commits to "0" and works in "1", which it refills from "0" when the game
 * starts. "1" can be half written, so only "0" is ever read.
 */
fs::path committed(const fs::path& live) {
    return live / "0";
}

/** nullopt when there is nothing safe to work with. */
std::optional<SaveTree> read_live(const fs::path& live) {
    std::error_code ec;
    recover_tree(committed(live));
    if (!fs::is_directory(committed(live), ec) || fs::is_symlink(committed(live), ec)) {
        // Without "0" Ryujinx was cut off mid-commit; it finishes that itself.
        return std::nullopt;
    }
    return read_tree(committed(live));
}

// ---- Whose save the live one is ----

struct Owner {
    /** Empty when no entry owns the live save. */
    std::string stem;
    /** Its entry was deleted at this time; what is older must not come back. */
    std::optional<fs::file_time_type> deleted;
};

fs::path owner_file(const SaveUser& user, const Part& part, const std::string& title_id) {
    return switch_entries_directory(user) / ("." + std::string(part.name) + "_owner." + title_id);
}

void write_owner(
    const SaveUser& user, const Part& part, const std::string& title_id, std::string_view stem) {
    write_line(owner_file(user, part, title_id), stem);
}

/** Entries of this title, by the title id noted in them. */
std::vector<std::string> entries_of_title(const SaveUser& user, const std::string& title_id) {
    std::vector<std::string> stems;
    std::error_code ec;
    for (fs::directory_iterator it(switch_entries_directory(user), ec);
         !ec && it != fs::directory_iterator{};
         it.increment(ec)) {
        const auto name = it->path().filename().string();
        if (it->is_directory(ec) && name.front() != '.' && read_entry_title_id(it->path()) == title_id) {
            stems.push_back(name);
        }
    }
    return stems;
}

/** Before owner files, each launch left a stamp in the entry: stem, title id, time. */
std::string last_stamped_entry(const SaveUser& user, const std::string& title_id) {
    std::string best;
    unsigned long long best_time = 0;
    std::error_code ec;
    for (fs::directory_iterator it(switch_entries_directory(user), ec);
         !ec && it != fs::directory_iterator{};
         it.increment(ec)) {
        std::ifstream in(it->path() / kLaunchStamp);
        std::string stem;
        std::string title;
        unsigned long long time = 0;
        if (std::getline(in, stem) && std::getline(in, title) && in >> time && time > best_time
            && stem == it->path().filename().string() && normalize_switch_title_id(title) == title_id) {
            best = stem;
            best_time = time;
        }
    }
    return best;
}

Owner read_owner(const SaveUser& user, const Part& part, const std::string& title_id) {
    const auto path = owner_file(user, part, title_id);
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        return {is_account(part) ? last_stamped_entry(user, title_id) : std::string{}, std::nullopt};
    }
    std::ifstream in(path);
    Owner owner;
    std::string note;
    std::getline(in, owner.stem);
    if (std::getline(in, note) && note == "deleted") {
        owner.stem.clear();
        owner.deleted = fs::last_write_time(path, ec);
    }
    return owner;
}

/**
 * The entry that unowned live progress belongs to: the one being played, unless it
 * has a save of its own or another version of the game may have made it.
 */
bool may_adopt(
    const SaveUser& user, const Part& part, const std::string& title_id, const std::string& stem) {
    for (const auto& other : entries_of_title(user, title_id)) {
        const auto files = read_entry(part, switch_entry_directory(user, other));
        if (!files || !files->empty()) {
            return false;
        }
    }
    const auto own = read_entry(part, switch_entry_directory(user, stem));
    return own && own->empty();
}

// ---- The two directions ----

fs::path backup_directory(const SaveUser& user, const std::string& stem) {
    return switch_entries_directory(user) / ".prelaunch" / stem;
}

bool back_up(const SaveUser& user, const std::string& stem, const std::string& name,
             const fs::path& from, const SaveTree& files) {
    if (files.empty()) {
        return true;
    }
    std::error_code ec;
    fs::create_directories(backup_directory(user, stem), ec);
    return replace_tree(from, files, backup_directory(user, stem) / name);
}

bool bring_back(
    const SaveUser& user,
    const Part& part,
    const std::string& title_id,
    const fs::path& live,
    const SaveTree& files,
    const std::string& stem) {
    const auto entry = switch_entry_directory(user, stem);
    const auto replaced = read_entry(part, entry);
    if (!replaced
        || (newest_file(*replaced) > newest_file(files)
            && !back_up(user, stem, std::string(part.name) + "-replaced", entry_files_root(part, entry), *replaced))
        || !write_entry(part, committed(live), files, entry)) {
        return false;
    }
    write_owner(user, part, title_id, stem);
    std::cout << "switch saves: brought back " << files.size() << " " << part.name
              << " file(s) to \"" << stem << "\"\n";
    return true;
}

/** Does the live save hold progress that its entry does not? */
bool live_is_ahead(const Part& part, const fs::path& entry, const SaveTree& live, const SaveTree& kept) {
    if (live.empty() || live == kept) {
        return false;
    }
    if (newest_file(live) > newest_file(kept)) {
        return true;
    }
    // Folders used to be left out, so an entry from then lacks part of the save.
    std::error_code ec;
    return is_account(part) && !folders_of(live).empty() && !fs::exists(entry / kSaveFolders, ec);
}

void put_in_place(const SaveUser& user, const Part& part, const std::string& title_id, const std::string& stem) {
    const auto live = find_live(user, part, title_id);
    if (live.empty()) {
        // The game is about to make a new save, which must not pass for one an entry has.
        const auto files = read_entry(part, switch_entry_directory(user, stem));
        if (!files || !files->empty() || !read_owner(user, part, title_id).stem.empty()) {
            write_owner(user, part, title_id, "");
        }
        return;
    }
    const auto live_files = read_live(live);
    if (!live_files) {
        return;
    }
    const auto entry = switch_entry_directory(user, stem);
    recover_entry(part, entry);

    // First, bring progress that is only in the live save to where it belongs.
    bool live_is_kept = live_files->empty();
    const auto owner = read_owner(user, part, title_id);
    const bool discarded = owner.deleted && newest_file(*live_files) <= *owner.deleted;
    auto keeper = owner.stem;
    if (keeper.empty() && !discarded && may_adopt(user, part, title_id, stem)) {
        keeper = stem;
    }
    if (!live_is_kept && !keeper.empty()) {
        const auto keeper_entry = switch_entry_directory(user, keeper);
        recover_entry(part, keeper_entry);
        const auto kept = read_entry(part, keeper_entry);
        if (!kept) {
            return;
        }
        live_is_kept = *kept == *live_files;
        if (live_is_ahead(part, keeper_entry, *live_files, *kept)) {
            if (!bring_back(user, part, title_id, live, *live_files, keeper)) {
                return;
            }
            live_is_kept = true;
        }
    }

    const auto files = read_entry(part, entry);
    if (!files) {
        return;
    }
    const auto root = entry_files_root(part, entry);
    (void)back_up(user, stem, part.name, root, *files);
    if (*files != *live_files) {
        if (!live_is_kept
            && !back_up(user, stem, std::string(part.name) + "-replaced", committed(live), *live_files)) {
            return;
        }
        if (!replace_tree(root, *files, committed(live)) || !replace_tree(root, *files, live / "1")) {
            return;
        }
        std::cout << "switch saves: \"" << stem << "\" starts with " << files->size() << " "
                  << part.name << " file(s)\n";
    }
    write_owner(user, part, title_id, stem);
}

void bring_back_after_exit(
    const SaveUser& user, const Part& part, const std::string& title_id, const std::string& stem) {
    const auto live = find_live(user, part, title_id);
    if (live.empty()) {
        return;
    }
    const auto entry = switch_entry_directory(user, stem);
    recover_entry(part, entry);
    const auto live_files = read_live(live);
    const auto files = read_entry(part, entry);
    if (!live_files || !files || !live_is_ahead(part, entry, *live_files, *files)) {
        return;
    }
    const auto owner = read_owner(user, part, title_id);
    if (owner.deleted && newest_file(*live_files) <= *owner.deleted) {
        return;
    }
    if (owner.stem.empty() ? !files->empty() : owner.stem != stem) {
        std::cerr << "switch saves: Ryujinx's " << part.name << " save is not the one of \"" << stem
                  << "\"; its copy is left alone\n";
        return;
    }
    (void)bring_back(user, part, title_id, live, *live_files, stem);
}

// ---- Yuzu ----

fs::path yuzu_save_directory(const SaveUser& user, const std::string& title_id) {
    const auto accounts =
        user.directory / "yuzu" / "xdg-data" / "yuzu" / "nand" / "user" / "save" / "0000000000000000";
    std::error_code ec;
    if (!fs::is_directory(accounts, ec)) {
        return {};
    }
    fs::path first;
    for (const auto& account : fs::directory_iterator(accounts, ec)) {
        if (!account.is_directory(ec)) {
            continue;
        }
        if (first.empty()) {
            first = account.path();
        }
        for (const auto& title : fs::directory_iterator(account.path(), ec)) {
            if (normalize_switch_title_id(title.path().filename().string()) == title_id) {
                return title.path();
            }
        }
    }
    return (first.empty() ? accounts / "00000000000000000000000000000000" : first) / title_id;
}

/** Yuzu reads and writes the entry itself, through a link in place of its own directory. */
void link_yuzu(const SaveUser& user, const std::string& title_id, const std::string& stem) {
    const auto link = yuzu_save_directory(user, title_id);
    if (link.empty()) {
        return;
    }
    const auto entry = switch_entry_directory(user, stem);
    std::error_code ec;
    if (fs::is_symlink(link, ec)) {
        if (fs::read_symlink(link, ec) == entry) {
            return;
        }
        fs::remove(link, ec);
    } else if (fs::exists(link, ec)) {
        const auto files = read_tree(link);
        if (!files || !back_up(user, stem, "yuzu-replaced", link, *files)) {
            return;
        }
        if (may_adopt(user, kAccount, title_id, stem) && !write_entry(kAccount, link, *files, entry)) {
            return;
        }
        fs::remove_all(link, ec);
    }
    fs::create_directories(link.parent_path(), ec);
    fs::create_directory_symlink(entry, link, ec);
    if (ec) {
        std::cerr << "switch saves: could not link " << link << " to " << entry << ": "
                  << ec.message() << '\n';
    }
}

// ---- Entries ----

/** Saves were once filed by title id. The first entry of the title to be played gets them. */
void claim_title_id_entry(const SaveUser& user, const std::string& title_id, const std::string& stem) {
    const auto entry = switch_entry_directory(user, stem);
    const auto legacy = switch_entry_directory(user, title_id);
    if (stem == title_id || switch_entry_has_account_save(entry) || !switch_entry_has_account_save(legacy)) {
        return;
    }
    const auto claimed_by = first_line(legacy / kClaimedByStem);
    if (!claimed_by.empty() && claimed_by != stem) {
        return;
    }
    const auto files = read_account_save(legacy);
    if (!files || !write_entry(kAccount, legacy, *files, entry)) {
        return;
    }
    write_line(entry / kClaimedFromTitleId, title_id);
    write_line(legacy / kClaimedByStem, stem);
    std::cout << "switch saves: \"" << stem << "\" takes over the saves of " << title_id << '\n';
}

/** Make the entry's directory and note the title id in it. */
void prepare_entry(const SaveUser& user, const std::string& title_id, const std::string& stem) {
    const auto entry = switch_entry_directory(user, stem);
    std::error_code ec;
    if (fs::is_symlink(entry, ec)) {
        fs::remove(entry, ec); // An older layout linked names to title ids.
    }
    fs::create_directories(entry, ec);
    if (!title_id.empty()) {
        claim_title_id_entry(user, title_id, stem);
        write_entry_title_id(entry, title_id);
    }
}

} // namespace

std::uint64_t switch_entry_bytes(const fs::path& entry) {
    std::uint64_t bytes = 0;
    for (const auto& part : {kAccount, kConsole}) {
        if (const auto files = read_entry(part, entry)) {
            for (const auto& [path, stamp] : *files) {
                bytes += stamp.size;
            }
        }
    }
    return bytes;
}

bool switch_entry_has_account_save(const fs::path& entry) {
    const auto files = read_account_save(entry);
    return files && !files->empty();
}

void forget_live_switch_save(const SaveUser& user, const std::string& stem) {
    const auto title_id = read_entry_title_id(switch_entry_directory(user, stem));
    if (title_id.empty()) {
        return;
    }
    for (const auto& part : {kAccount, kConsole}) {
        if (read_owner(user, part, title_id).stem == stem) {
            write_owner(user, part, title_id, "\ndeleted");
        }
    }
}

void rename_live_switch_save(
    const SaveUser& user, const std::string& old_stem, const std::string& new_stem) {
    const auto title_id = read_entry_title_id(switch_entry_directory(user, new_stem));
    if (title_id.empty()) {
        return;
    }
    for (const auto& part : {kAccount, kConsole}) {
        std::error_code ec;
        const auto path = owner_file(user, part, title_id);
        // Without an owner file the stamp in the entry decides, and that has the old name.
        const auto owner = fs::exists(path, ec)
            ? first_line(path)
            : first_line(switch_entry_directory(user, new_stem) / kLaunchStamp);
        if (owner == old_stem) {
            write_owner(user, part, title_id, new_stem);
        }
    }
}

void SwitchSaves::before_launch(const SaveUser& user, const SaveLaunch& launch) const {
    if (launch.stem.empty()) {
        return;
    }
    const auto title_id = normalize_switch_title_id(launch.title_id);
    prepare_entry(user, title_id, launch.stem);
    if (title_id.empty()) {
        std::cout << "switch saves: \"" << launch.stem << "\" has no known title id yet; not copied\n";
        return;
    }
    link_yuzu(user, title_id, launch.stem);
    put_in_place(user, kAccount, title_id, launch.stem);
    put_in_place(user, kConsole, title_id, launch.stem);
}

void SwitchSaves::after_exit(const SaveUser& user, const SaveLaunch& launch) const {
    const auto title_id = normalize_switch_title_id(launch.title_id);
    if (launch.stem.empty() || title_id.empty()) {
        return;
    }
    prepare_entry(user, title_id, launch.stem);
    bring_back_after_exit(user, kAccount, title_id, launch.stem);
    bring_back_after_exit(user, kConsole, title_id, launch.stem);
    link_yuzu(user, title_id, launch.stem);
}

} // namespace archstreamer::saves
