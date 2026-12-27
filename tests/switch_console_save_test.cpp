// Saves a Switch game files under the console: copied out after a session, put back
// at launch, and never replaced by nothing. Links only archstreamer_emulators.
#include "host/emulators/switch_console_save.hpp"
#include "host/emulators/switch_save_share.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>

using namespace archstreamer;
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

struct Console {
    SaveProfile profile;
    fs::path saves;
    fs::path live;

    explicit Console(const fs::path& root) {
        profile.username = root.filename().string();
        profile.user_directory = root;
        saves = root / "switch" / "saves";
        live = root / "ryujinx" / "xdg-config" / "Ryujinx" / "bis" / "user" / "save" / "0000000000000007";
    }

    void create_live(char type = 3) const {
        std::string extra(512, '\0');
        extra.replace(0, 8, std::string("\x00\x00\x34\x12\xcd\xab\x00\x01", 8));
        extra[8] = type == 1 ? 1 : 0;
        extra[0x20] = type;
        write(live / "ExtraData0", extra);
        fs::create_directories(live / "0");
        fs::create_directories(live / "1");
    }

    /** A finished save, with another one under way in the working copy. */
    void play(const std::string& island) const {
        write(live / "0" / "main.dat", island);
        write(live / "0" / "Villager0" / "personal.dat", island + " resident");
        write(live / "1" / "main.dat", "half written");
    }

    std::string island() const { return read(live / "0" / "main.dat"); }
    std::string resident() const { return read(live / "0" / "Villager0" / "personal.dat"); }
    std::string copy(const std::string& stem) const { return read(saves / stem / "console" / "main.dat"); }
    void launch(const std::string& stem) const { sync_catalog_switch_save_for_launch(profile, stem, kTitle); }
    void exit(const std::string& stem) const { sync_catalog_switch_save_after_exit(profile, stem, kTitle); }
};

void test_first_session(const fs::path& root) {
    const Console c(root);
    c.launch("Town");
    c.create_live();
    c.play("first");
    c.exit("Town");
    require(c.copy("Town") == "first", "the save is copied out after the session");
    require(read(c.saves / "Town" / "console" / "Villager0" / "personal.dat") == "first resident",
            "with its folders");
    require(c.island() == "first" && read(c.live / "1" / "main.dat") == "half written",
            "the live save is not touched");
}

void test_existing_save_without_copy(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("months of work");
    fs::create_directories(c.saves / "Town");
    c.launch("Town");
    require(c.island() == "months of work" && c.resident() == "months of work resident",
            "an empty entry does not wipe the live save");
    require(c.copy("Town") == "months of work", "it is copied out instead");
}

void test_crash_before_copy(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("old");
    c.launch("Town");
    c.play("new");
    c.launch("Town");
    require(c.island() == "new" && c.copy("Town") == "new", "progress of a crashed session is kept");
    require(read(c.saves / ".prelaunch" / "Town" / "console" / "main.dat") == "new", "and backed up");
}

void test_two_entries(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("one");
    c.exit("Town");
    c.launch("Town (2.0)");
    require(c.island().empty() && c.resident().empty(), "another entry has its own save");
    require(c.copy("Town") == "one", "the first keeps its copy");
    c.exit("Town (2.0)");
    require(c.copy("Town (2.0)").empty(), "nothing saved, nothing copied");
    c.play("two");
    c.launch("Town");
    require(c.copy("Town (2.0)") == "two", "unsaved progress goes to the entry that made it");
    require(c.island() == "one" && c.resident() == "one resident", "the first entry gets its save back");
    require(read(c.live / "1" / "main.dat") == "one", "in the working copy too");
}

void test_deleted(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("gone");
    c.exit("Town");
    fs::remove_all(c.saves / "Town");
    c.launch("Town");
    require(c.island().empty() && c.copy("Town").empty(), "a deleted save does not come back");
    require(read(c.saves / ".prelaunch" / "Town" / "console-replaced" / "main.dat") == "gone",
            "but is still in the backup");
    c.play("fresh");
    c.launch("Town");
    require(c.island() == "fresh", "a new game after that is kept");
}

void test_new_emulator_profile(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("precious");
    c.exit("Town");
    fs::remove_all(root / "ryujinx");
    c.launch("Town");
    c.create_live();
    c.play("blank new game");
    c.exit("Town");
    require(c.copy("Town") == "precious", "a new game on a new profile does not replace the copy");
    c.launch("Town");
    require(c.island() == "precious", "the copy goes back in at the next launch");
    require(read(c.saves / ".prelaunch" / "Town" / "console-replaced" / "main.dat") == "blank new game",
            "the save it replaced is backed up");
}

void test_unfinished_commit(const fs::path& root) {
    const Console c(root);
    c.create_live();
    c.play("saved");
    c.exit("Town");
    fs::rename(c.live / "0", c.live / "_");
    c.exit("Town");
    c.launch("Town");
    require(read(c.live / "_" / "main.dat") == "saved" && !fs::exists(c.live / "0"),
            "an interrupted commit is left to the emulator");
    require(c.copy("Town") == "saved", "the copy stays");
}

void test_account_save(const fs::path& root) {
    const Console c(root);
    c.create_live(1);
    write(c.live / "0" / "main", "player");
    c.exit("Racer");
    require(read(c.saves / "Racer" / "main") == "player" && !fs::exists(c.saves / "Racer" / "console"),
            "an account save is copied as before");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-console-save-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        test_first_session(root / "first");
        test_existing_save_without_copy(root / "existing");
        test_crash_before_copy(root / "crash");
        test_two_entries(root / "entries");
        test_deleted(root / "deleted");
        test_new_emulator_profile(root / "profile");
        test_unfinished_commit(root / "commit");
        test_account_save(root / "account");
        std::cout << "switch console save tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
