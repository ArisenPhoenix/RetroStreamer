// Switch saves: copied out of Ryujinx after a session, put back at launch, and never
// replaced by nothing. Everything runs for account and for console saves.
// Links only archstreamer_catalog.
#include "host/catalog/saves/save_tree.hpp"
#include "host/catalog/saves/switch_saves.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

using namespace archstreamer::saves;
namespace fs = std::filesystem;

namespace {

constexpr const char* kTitle = "0100abcd12340000";

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

/** Later calls give later file times, whatever the clock's resolution. */
void write(const fs::path& path, const std::string& bytes) {
    static auto time = fs::file_time_type::clock::now() - std::chrono::hours(1);
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
    fs::last_write_time(path, time += std::chrono::seconds(1));
}

struct Kind {
    char type;
    const char* name;
    const char* folder;
};
constexpr Kind kAccount{1, "account", ""};
constexpr Kind kConsole{3, "console", "console"};

struct User {
    SaveUser user;
    Kind kind;
    fs::path saves;
    fs::path live;

    User(const fs::path& root, Kind save_kind) : user{root.filename().string(), root}, kind(save_kind) {
        saves = root / "switch" / "saves";
        live = root / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save" / "0000000000000007";
    }

    void create_live() const {
        std::string extra(512, '\0');
        extra.replace(0, 8, std::string("\x00\x00\x34\x12\xcd\xab\x00\x01", 8));
        extra[8] = kind.type == 1 ? 1 : 0;
        extra[0x20] = kind.type;
        write(live / "ExtraData0", extra);
        fs::create_directories(live / "0");
        fs::create_directories(live / "1");
    }

    /** A finished save, with another one under way in the working copy. */
    void play(const std::string& bytes) const {
        write(live / "0" / "main.dat", bytes);
        write(live / "0" / "Slot0" / "personal.dat", bytes + " folder");
        write(live / "1" / "main.dat", "half written");
    }

    fs::path entry(const std::string& stem) const { return saves / stem / kind.folder; }
    std::string game() const { return read(live / "0" / "main.dat"); }
    std::string folder() const { return read(live / "0" / "Slot0" / "personal.dat"); }
    std::string copy(const std::string& stem) const { return read(entry(stem) / "main.dat"); }
    std::string backup(const std::string& stem, const std::string& suffix = {}) const {
        return read(saves / ".prelaunch" / stem / (kind.name + suffix) / "main.dat");
    }
    void launch(const std::string& stem) const { switch_saves().before_launch(user, {stem, kTitle}); }
    void exit(const std::string& stem) const { switch_saves().after_exit(user, {stem, kTitle}); }
};

void test_first_session(const User& u) {
    u.launch("Town");
    u.create_live();
    u.play("first");
    u.exit("Town");
    require(u.copy("Town") == "first", "the save is copied out after the session");
    require(read(u.entry("Town") / "Slot0" / "personal.dat") == "first folder", "with its folders");
    require(u.game() == "first" && read(u.live / "1" / "main.dat") == "half written",
            "the live save is not touched");
    require(switch_entry_bytes(u.saves / "Town") == 17, "its size counts the folders");
}

void test_existing_save_without_copy(const User& u) {
    u.create_live();
    u.play("months of work");
    fs::create_directories(u.saves / "Town");
    u.launch("Town");
    require(u.game() == "months of work" && u.folder() == "months of work folder",
            "an empty entry does not wipe the live save");
    require(u.copy("Town") == "months of work", "it is copied out instead");
}

void test_crash_before_copy(const User& u) {
    u.create_live();
    u.play("old");
    u.launch("Town");
    u.play("new");
    u.launch("Town");
    require(u.game() == "new" && u.copy("Town") == "new", "progress of a crashed session is kept");
    require(u.backup("Town") == "new", "and backed up");
}

void test_two_entries(const User& u) {
    u.create_live();
    u.play("one");
    u.exit("Town");
    u.launch("Town (2.0)");
    require(u.game().empty() && u.folder().empty(), "another entry has its own save");
    require(u.copy("Town") == "one", "the first keeps its copy");
    u.exit("Town (2.0)");
    require(u.copy("Town (2.0)").empty(), "nothing saved, nothing copied");
    u.play("two");
    u.launch("Town");
    require(u.copy("Town (2.0)") == "two", "unsaved progress goes to the entry that made it");
    require(u.game() == "one" && u.folder() == "one folder", "the first entry gets its save back");
    require(read(u.live / "1" / "main.dat") == "one", "in the working copy too");
}

void test_deleted(const User& u) {
    u.create_live();
    u.play("gone");
    u.exit("Town");
    fs::last_write_time(u.live / "0" / "main.dat", fs::file_time_type::clock::now() - std::chrono::minutes(1));
    switch_saves().remove(u.user, "Town");
    require(!fs::exists(u.saves / "Town") && u.game() == "gone", "a running game keeps its files");
    u.launch("Town");
    require(u.game().empty() && u.copy("Town").empty(), "a deleted save does not come back");
    require(u.backup("Town", "-replaced") == "gone", "but is still in the backup");
    u.play("fresh");
    u.launch("Town");
    require(u.game() == "fresh" && u.copy("Town") == "fresh", "a new game after that is kept");
}

void test_deleted_by_hand(const User& u) {
    u.create_live();
    u.play("still here");
    u.exit("Town");
    fs::remove_all(u.saves / "Town");
    u.launch("Town");
    require(u.game() == "still here" && u.copy("Town") == "still here",
            "an entry that just went missing is restored");
}

void test_new_emulator_profile(const User& u) {
    u.create_live();
    u.play("precious");
    u.exit("Town");
    fs::remove_all(u.user.directory / "ryujinx");
    u.launch("Town");
    u.create_live();
    u.play("blank new game");
    u.exit("Town");
    require(u.copy("Town") == "precious", "a new game on a new profile does not replace the copy");
    u.launch("Town");
    require(u.game() == "precious", "the copy goes back in at the next launch");
    require(u.backup("Town", "-replaced") == "blank new game", "the save it replaced is backed up");
}

void test_unfinished_commit(const User& u) {
    u.create_live();
    u.play("saved");
    u.exit("Town");
    fs::rename(u.live / "0", u.live / "_");
    u.exit("Town");
    u.launch("Town");
    require(read(u.live / "_" / "main.dat") == "saved" && !fs::exists(u.live / "0"),
            "an interrupted commit is left to the emulator");
    require(u.copy("Town") == "saved", "the copy stays");
}

void test_rename(const User& u) {
    u.create_live();
    u.play("before");
    u.exit("Town (1.0)");
    std::vector<std::string> effects;
    switch_saves().rename(u.user, "Town (1.0)", "Village (1.0)", effects);
    require(effects.size() == 1 && u.copy("Village (1.0)") == "before", "the entry follows the game's name");
    u.play("after");
    u.launch("Village (1.0)");
    require(u.game() == "after" && u.copy("Village (1.0)") == "after", "and still owns the live save");
}

/** What earlier versions left: a launch stamp, loose files only, folders not copied. */
void test_older_entry(const User& u) {
    u.create_live();
    u.play("progress");
    write(u.saves / "Town" / "main.dat", "progress");
    write(u.saves / "Town" / ".title_id", std::string(kTitle) + "\n");
    write(u.saves / "Town" / ".launch_stamp", std::string("Town\n") + kTitle + "\n1798000000\n");
    write(u.saves / "Town" / "bac" / "main.dat", "kept by hand");
    fs::create_directories(u.saves / "Town (2.0)");
    u.launch("Town (2.0)");
    require(read(u.saves / "Town" / "Slot0" / "personal.dat") == "progress folder",
            "the folders reach the entry that was played last");
    require(u.game().empty(), "and the other one starts fresh");
    u.launch("Town");
    require(u.game() == "progress" && u.folder() == "progress folder", "the save is whole again");
    require(!fs::exists(u.live / "0" / "bac"), "a folder put beside it does not reach the game");
    require(read(u.saves / "Town" / "bac" / "main.dat") == "kept by hand", "and stays where it is");
}

void test_title_id_entry(const User& u) {
    write(u.saves / kTitle / "main.dat", "oldest layout");
    u.create_live();
    u.launch("Town");
    require(u.copy("Town") == "oldest layout" && u.game() == "oldest layout", "it goes to the first entry");
    u.launch("Town (2.0)");
    require(u.game().empty(), "and to no other");
}

void test_yuzu(const User& u) {
    const auto title = u.user.directory / "yuzu" / "xdg-data" / "yuzu" / "nand" / "user" / "save"
        / "0000000000000000" / "ABCD" / kTitle;
    write(title / "main.dat", "from yuzu");
    u.launch("Town");
    require(fs::is_symlink(title) && u.copy("Town") == "from yuzu", "a save of its own is taken over");
    write(title / "main.dat", "played on");
    require(u.copy("Town") == "played on", "it writes into the entry");
    u.create_live();
    u.launch("Town");
    require(u.game() == "played on", "Ryujinx continues from there");
}

void test_both_kinds(const fs::path& root) {
    const User account(root, kAccount);
    User console(root, kConsole);
    console.live = account.live.parent_path() / "0000000000000008";
    account.create_live();
    console.create_live();
    account.play("player");
    console.play("console");
    account.exit("Town");
    require(account.copy("Town") == "player" && console.copy("Town") == "console", "kept apart in one entry");
    fs::remove_all(root / "ryujinx");
    account.create_live();
    console.create_live();
    account.launch("Town");
    require(account.game() == "player" && console.game() == "console", "and put back apart");
    require(!fs::exists(account.live / "0" / "console"), "neither holds the other");
}

void test_failed_copy(const fs::path& root) {
    write(root / "from" / "a", "new");
    write(root / "to" / "a", "old");
    write(root / "to" / "own", "other");
    auto files = *read_tree(root / "from");
    files["missing"] = {};
    const auto old_files = SaveTree{{"a", {}}};
    require(!replace_tree(root / "from", files, root / "to") && !replace_files(root / "from", files, root / "to", old_files),
            "a file that cannot be read fails the copy");
    require(read(root / "to" / "a") == "old" && read(root / "to" / "own") == "other"
                && read_tree(root / "to")->size() == 2 && !fs::exists(root / ".to.incoming"),
            "which leaves what was there");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-switch-saves-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        for (const auto& kind : {kAccount, kConsole}) {
            const auto run = [&](void (*test)(const User&), const char* name) {
                try {
                    test(User(root / kind.name / name, kind));
                } catch (const std::exception& error) {
                    throw std::runtime_error(std::string(kind.name) + " save, " + name + ": " + error.what());
                }
            };
            run(test_first_session, "first");
            run(test_existing_save_without_copy, "existing");
            run(test_crash_before_copy, "crash");
            run(test_two_entries, "entries");
            run(test_deleted, "deleted");
            run(test_deleted_by_hand, "missing");
            run(test_new_emulator_profile, "profile");
            run(test_unfinished_commit, "commit");
            run(test_rename, "rename");
        }
        test_older_entry(User(root / "older", kAccount));
        test_title_id_entry(User(root / "title-id", kAccount));
        test_yuzu(User(root / "yuzu", kAccount));
        test_both_kinds(root / "both");
        test_failed_copy(root / "failed");
        std::cout << "switch saves tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
