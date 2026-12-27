// Regression: a .nsz handed straight to Ryujinx hung it before the game loaded,
// and the session sat on a frozen frame until the client gave up. Now the host
// refuses .nsz up front (repoint the .m3m at a decompressed .nsp) and a startup
// watchdog ends any launch that never reaches loading the game.
#include "common/dlc_paths.hpp"
#include "common/m3m_playlist.hpp"
#include "host/emulators/switch/switch_content_format.hpp"
#include "host/emulators/switch/switch_fs.hpp"
#include "host/emulators/switch/ryujinx_startup_watchdog.hpp"
#include "host/emulators/switch/ryujinx_title_updates.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include <unistd.h>

using namespace archstreamer;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        std::cerr << "FAIL: " << what << '\n';
        ++failures;
    }
}

void write(const fs::path& path, const std::string& text, bool append = false) {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, append ? std::ios::app : std::ios::trunc);
    out << text;
}

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream out;
    out << in.rdbuf();
    return out.str();
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

const char* kStuckLog =
    "00:00:00.268 |N| Application PrintSystemInfo: Logs Enabled: Info, Warning, Error\n"
    "00:00:00.269 |N| Application PrintSystemInfo: Launch Mode: UserProfile\n";

void test_classify() {
    check(classify_ryujinx_startup_line(
              "00:00:00.269 |N| Application PrintSystemInfo: Launch Mode: UserProfile") ==
              RyujinxStartupLine::Other,
          "launch mode is not progress");
    check(classify_ryujinx_startup_line(
              "00:00:00.225 |N| Application LoadGuestApplication: Loading content archive from 'x.nsp'.") ==
              RyujinxStartupLine::GuestLoading,
          "content archive line means loading");
    check(classify_ryujinx_startup_line(
              "00:00:00.300 |E| Application CheckLaunchState: Couldn't find any application in 'x.nsz'.") ==
              RyujinxStartupLine::Fatal,
          "no application is fatal");
    check(classify_ryujinx_startup_line("00:00:00.300 |W| Application Foo: Unhandled exception") ==
              RyujinxStartupLine::Other,
          "warnings are not fatal");
}

void test_watchdog(const fs::path& root) {
    const auto start = RyujinxStartupWatchdog::Clock::now();

    {   // Stuck at "Launch Mode" like the Dec 6 Z-A launch; an older log that did load is ignored.
        const auto logs = root / "stuck";
        write(logs / "Ryujinx_1.3.3_2026-11-25_18-01-24.log",
              "00:00:00.225 |N| Application LoadGuestApplication: Loading content archive from 'a.nsp'.\n");
        RyujinxStartupWatchdog dog(logs, 60s, start);
        write(logs / "Ryujinx_1.3.3_2026-12-06_15-36-05.log", kStuckLog);
        check(!dog.poll(start + 10s).has_value(), "no failure before timeout");
        check(!dog.guest_loading(), "older log must not count as loading");
        const auto failure = dog.poll(start + 61s);
        check(failure.has_value(), "stuck launch reported after timeout");
        if (failure) {
            check(contains(*failure, "within 60s"), "message names timeout: " + *failure);
            check(contains(*failure, "Launch Mode: UserProfile"), "message names last line: " + *failure);
        }
        check(dog.settled(), "settled after firing");
        check(!dog.poll(start + 62s).has_value(), "fires once");
    }

    {   // Normal launch: loading line appears, watchdog stands down.
        const auto logs = root / "ok";
        fs::create_directories(logs);
        RyujinxStartupWatchdog dog(logs, 60s, start);
        const auto log = logs / "Ryujinx_1.3.3_2026-12-06_16-00-00.log";
        write(log, kStuckLog);
        check(!dog.poll(start + 1s).has_value(), "still starting");
        write(log,
              "00:00:00.075 |I| Gpu : Backend Threading (Auto): True\n"
              "00:00:00.225 |N| Application LoadGuestApplication: Loading content archive from 'x.nsp'.\n",
              true);
        check(!dog.poll(start + 2s).has_value(), "loading is not a failure");
        check(dog.guest_loading() && dog.settled(), "loading detected");
        check(!dog.poll(start + 120s).has_value(), "no timeout after loading");
    }

    {   // Fatal startup error ends it immediately.
        const auto logs = root / "fatal";
        fs::create_directories(logs);
        RyujinxStartupWatchdog dog(logs, 60s, start);
        write(logs / "Ryujinx_x.log",
              std::string(kStuckLog) +
                  "00:00:00.300 |E| Application CheckLaunchState: Couldn't find any application in 'g.nsz'.\n");
        const auto failure = dog.poll(start + 1s);
        check(failure.has_value() && contains(*failure, "Couldn't find any application"),
              "fatal line reported early");
    }

    {   // Ryujinx never even wrote a log.
        const auto logs = root / "none";
        fs::create_directories(logs);
        RyujinxStartupWatchdog dog(logs, 30s, start);
        const auto failure = dog.poll(start + 31s);
        check(failure.has_value() && contains(*failure, "no Ryujinx log"), "missing log reported");
    }
}

void test_compressed_content(const fs::path& root) {
    check(is_compressed_switch_container("a/Game.NSZ"), ".NSZ detected");
    check(is_compressed_switch_container("Game.xcz"), ".xcz detected");
    check(!is_compressed_switch_container("Game.nsp"), ".nsp passes through");
    check(!ryujinx_unsupported_content_message("Game.nsp", true).has_value(), "nsp launches");
    check(!ryujinx_unsupported_content_message("Game.xci", false).has_value(), "xci launches");

    const auto via_m3m = ryujinx_unsupported_content_message(
        "Pokemon Legends Z-A [0100F43008C44000][v0] (4.02 GB).nsz", true);
    check(via_m3m.has_value(), "nsz refused");
    if (via_m3m) {
        check(contains(*via_m3m, "ROM=") && contains(*via_m3m, ".nsp"),
              "m3m hint names ROM= and .nsp: " + *via_m3m);
    }
    const auto bare = ryujinx_unsupported_content_message("Game.xcz", false);
    check(bare.has_value() && contains(*bare, ".xci") && !contains(*bare, "ROM="),
          "bare xcz hint: " + bare.value_or(""));

    // The fix: decompress once and repoint ROM= in the .m3m; the map resolves to the .nsp.
    const auto dir = root / "Switch";
    write(dir / "Pokemon Legends Z-A [0100F43008C44000][v0].nsp", "nsp");
    write(dir / "Pokemon Legends Z-A.m3m",
          "TITLE_ID=0100F43008C44000\n"
          "ROM=Pokemon Legends Z-A [0100F43008C44000][v0].nsp\n"
          "PATCH_TITLE_ID=0100F43008C44800\n"
          "BASE=Pokemon Legends Z-A\n");
    std::string error;
    const auto map = parse_m3m_playlist(dir / "Pokemon Legends Z-A.m3m", &error);
    check(map.has_value(), "m3m pointing at .nsp parses: " + error);
    if (map) {
        check(map->rom_path.extension() == ".nsp", "m3m resolves to the .nsp");
        check(!ryujinx_unsupported_content_message(map->rom_path, true).has_value(),
              "repointed m3m launches");
        check(!map->rom_has_several_games, "a ROM is one game unless the .m3m says otherwise");
    }
    write(dir / "Pokemon Legends Z-A.m3m", "ROM_HAS_SEVERAL_GAMES=1\n", true);
    const auto several = parse_m3m_playlist(dir / "Pokemon Legends Z-A.m3m", &error);
    check(several.has_value() && several->rom_has_several_games, "a cartridge of several games");
}

void test_key_sync(const fs::path& root) {
    // Managed keys updated (e.g. newer firmware) must reach profiles that already have keys.
    const auto managed = root / "managed";
    const auto profile = root / "profile";
    write(managed / "prod.keys", "master_key_14 = new\n");
    write(managed / "title.keys", "titles-new\n");
    write(managed / "key_retail.bin", "retail-managed");
    write(profile / "prod.keys", "master_key_0f = old\n");
    write(profile / "key_retail.bin", "retail-profile");

    check(switch_sync_key_files(managed, profile), "sync reports change");
    check(read(profile / "prod.keys") == "master_key_14 = new\n", "prod.keys replaced");
    check(read(profile / "title.keys") == "titles-new\n", "title.keys added");
    check(read(profile / "key_retail.bin") == "retail-profile", "other key files left alone");
    check(!switch_sync_key_files(managed, profile), "no change when identical");
}

// Regression: an update named "Saga, The - …" was not found for "The Saga - … (1.4)".
void test_update_of_another_name(const fs::path& root) {
    ::setenv("ARCHSTREAMER_DLC_ROOT", (root / "dlc").c_str(), 1);
    ::setenv("ARCHSTREAMER_SWITCH_UPDATES", (root / "updates").c_str(), 1);
    SaveProfile profile;
    profile.user_directory = root / "user";
    const std::string update = "Saga, The - Second Part [0100abcd12340800][v1.4][UPD].nsp";
    write(switch_dlc_game_directory("sha256:saga") / update, "not a real update");
    ensure_ryujinx_catalog_addons(
        profile, root / "Ryujinx", "sha256:saga", "The Saga - Second Part (1.4)", "0100abcd12340000");
    check(read(root / "Ryujinx" / "games" / "0100abcd12340000" / "updates.json").find(update)
              != std::string::npos,
          "an update in the game's folder is used whatever its name");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("switch_launch_guard_test-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);

    test_classify();
    test_watchdog(root / "watchdog");
    test_compressed_content(root / "content");
    test_key_sync(root / "keys");
    test_update_of_another_name(root / "addons");

    fs::remove_all(root);
    if (failures != 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "switch_launch_guard_test: ok\n";
    return 0;
}
