// Converting disc images to .chd, in a throwaway home and library.
// Links only archstreamer_catalog.
#include "common/backup_paths.hpp"
#include "host/catalog/disc_convert.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/game_recognition.hpp"
#include "host/emulators/archive_tool.hpp"
#include "host/emulators/libretro_core_registry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>

using namespace archstreamer;
namespace fs = std::filesystem;

namespace {

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

void write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/** Every file under a folder with its contents. */
std::map<std::string, std::string> snapshot(const fs::path& root) {
    std::map<std::string, std::string> files;
    if (fs::exists(root)) {
        for (const auto& entry : fs::recursive_directory_iterator(root)) {
            if (entry.is_regular_file()) {
                files[entry.path().lexically_relative(root).string()] = read(entry.path());
            }
        }
    }
    return files;
}

struct Library {
    fs::path root;
    fs::path games = root / "ROMS" / "Games";
    fs::path meta = root / "ROMS" / "Meta";
    fs::path backups = root / "ROMS" / "Backups";
    DiscConvertOptions options{games, {}, {}};

    void add_meta(const std::string& at, const std::string& name) const {
        write(meta / at, "{\"name\": \"" + name + "\"}");
    }

    ConvertibleGame find(const std::string& name) const {
        for (const auto& game : find_convertible_games(options).games) {
            if (game.display_name == name) {
                return game;
            }
        }
        throw std::runtime_error("not offered: " + name);
    }

    bool offers(const std::string& name) const {
        const auto games = find_convertible_games(options).games;
        return std::any_of(games.begin(), games.end(),
                           [&](const auto& game) { return game.display_name == name; });
    }

    DiscConvertOutcome convert(const ConvertibleGame& game) const {
        return convert_games({game}, options).games.at(0);
    }

    /** It must fail with this, leaving every file as it was. */
    void require_untouched(const ConvertibleGame& game, const std::string& text) const {
        const auto before = snapshot(root / "ROMS");
        const auto outcome = convert(game);
        require(!outcome.ok && outcome.message.find(text) != std::string::npos,
                "expected \"" + text + "\", got: " + outcome.message);
        require(snapshot(root / "ROMS") == before, "nothing changed after: " + text);
        require(GameMetaStore().find_by_content_path(game.catalog_path.string()).has_value(),
                "the database still points at the original after: " + text);
    }

    void require_catalog(const std::string& id, const fs::path& at, const std::string& system) const {
        const auto catalog = scan_game_catalog(games);
        const auto hosted = catalog.find_hosted(id);
        require(hosted && hosted->get().content_path == at, "same id at " + at.string());
        require(hosted->get().info.system_key == system, at.string() + " is " + system);
        const auto row = GameMetaStore().find_by_content_path(at.string());
        require(row && row->game_id == id, "in the database: " + at.string());
    }
};

const std::string kIso(2048 * 512, 'x');
const std::string kTrack(2352 * 600, 'y');

void use_chdman(const fs::path& root, const std::string& script) {
    const auto tool = root / "bin" / "chdman";
    fs::remove(tool);
    write(tool, "#!/bin/sh\n" + script);
    fs::permissions(tool, fs::perms::owner_all);
}

// Writes its arguments as the .chd.
constexpr const char* kFakeChdman = R"(printf 'Compressing, 50.0%% complete... (ratio=9%%)\r' >&2
[ "$1" = verify ] && exit 0
all="$*"
while [ $# -gt 0 ]; do [ "$1" = -o ] && out="$2"; shift; done
echo "$all" > "$out"
)";

void test_backup_root() {
    require(default_backup_root_for("/a/ROMS/Games") == "/a/ROMS/Backups", "default folder");
    require(default_backup_root_for("/a/ROMS/Games/") == "/a/ROMS/Backups", "trailing slash");
    require(backup_root_problem("/a/ROMS/Backups", "/a/ROMS/Games").empty(), "beside Games");
    require(backup_root_problem("/a/ROMS/Games2", "/a/ROMS/Games").empty(), "similar name");
    require(!backup_root_problem("/a/ROMS/Games", "/a/ROMS/Games").empty(), "Games itself");
    require(!backup_root_problem("/a/ROMS/Games/old", "/a/ROMS/Games/").empty(), "inside Games");
    require(!backup_root_problem("/a/ROMS/x/../Games/old", "/a/ROMS/Games").empty(), "through ..");
    require(!backup_root_problem("Backups", "/a/ROMS/Games").empty(), "relative");
}

void test_psp_chd_is_psp() {
    require(infer_system_key_from_path("/r/PSP/Game.chd") == "psp", "a .chd under PSP");
    const auto head = [](std::uint64_t bytes, std::uint32_t block) {
        std::string text = "MComprHD" + std::string(56, '\0');
        text[15] = 5;
        for (int i = 0; i < 8; ++i) {
            text[32 + i] = static_cast<char>(bytes >> (56 - 8 * i));
        }
        for (int i = 0; i < 4; ++i) {
            text[56 + i] = static_cast<char>(block >> (24 - 8 * i));
        }
        return read_game_header(text, "chd").system_key;
    };
    require(head(4'000'000'000, 2048) == "ps2", "too big for a PSP disc");
    require(head(1'200'000'000, 4096) == "ps2", "a DVD");
    require(head(1'200'000'000, 2048).empty(), "PSP or PS2");
}

void test_iso(const Library& lib) {
    write(lib.games / "PSP" / "Bats.iso", kIso);
    lib.add_meta("PSP/Bats.json", "Bats");
    write(lib.games / "PS2" / "Small (1.5).iso", kIso);
    lib.add_meta("PS2/Small (1.5).json", "Small (1.5)");

    const auto psp = lib.find("Bats");
    require(psp.problem.empty() && psp.kind == DiscKind::Dvd, "a PSP disc is ready: " + psp.problem);
    const auto outcome = lib.convert(psp);
    require(outcome.ok, "convert: " + outcome.message);
    require(outcome.bytes_before == kIso.size() && outcome.bytes_after < kIso.size(), "sizes");
    const auto chd = lib.games / "PSP" / "Bats.chd";
    const auto arguments = read(chd);
    require(arguments.find("createdvd") == 0 && arguments.find("-hs 2048") != std::string::npos,
            "PSP arguments: " + arguments);
    require(read(lib.backups / "PSP" / "Bats.iso") == kIso, "the original is backed up");
    require(!fs::exists(lib.games / "PSP" / "Bats.iso"), "and gone from the library");
    lib.require_catalog(psp.game_id, chd, "psp");
    require(!lib.offers("Bats"), "not offered again");
    require(find_convertible_games(lib.options).backup_bytes == kIso.size(), "size of the backups");

    auto small = lib.find("Small (1.5)");
    require(small.kind == DiscKind::Unknown, "a small PS2 disc could be either");
    lib.require_untouched(small, "CD or a DVD");
    small.kind = DiscKind::Cd;
    require(lib.convert(small).ok, "with an answer");
    require(read(lib.games / "PS2" / "Small (1.5).chd").find("createcd") == 0, "as a CD");
    lib.require_catalog(small.game_id, lib.games / "PS2" / "Small (1.5).chd", "ps2");
}

void test_cue_and_playlist(const Library& lib) {
    const auto folder = lib.games / "PS1" / "Quest";
    write(folder / "Quest.cue", "FILE \"Quest (USA).bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n");
    write(folder / "Quest (USA).bin", kTrack);
    lib.add_meta("PS1/Quest/Quest.json", "Quest");
    const auto quest = lib.find("Quest");
    require(lib.convert(quest).ok, "a .cue");
    lib.require_catalog(quest.game_id, folder / "Quest.chd", "ps1");
    require(snapshot(folder).size() == 1, "only the .chd is left");
    require(read(lib.backups / "PS1" / "Quest" / "Quest (USA).bin") == kTrack, "tracks are backed up");

    const auto saga = lib.games / "PS1" / "Saga";
    const std::string list = "# discs\r\nSaga (Disc 1).cue\r\nSaga (Disc 2).chd\r\nSaga (Disc 3).cue";
    write(saga / "Saga.m3u", list);
    for (const std::string disc : {"Saga (Disc 1)", "Saga (Disc 3)"}) {
        write(saga / (disc + ".cue"), "FILE \"" + disc + ".bin\" BINARY\n");
        write(saga / (disc + ".bin"), kTrack);
    }
    write(saga / "Saga (Disc 2).chd", "already");
    lib.add_meta("PS1/Saga/Saga.json", "Saga");
    const auto game = lib.find("Saga");
    require(game.discs.size() == 2 && game.originals.size() == 5, "two of three discs");
    const auto outcome = lib.convert(game);
    require(outcome.ok, "a playlist: " + outcome.message);
    require(read(saga / "Saga.m3u")
                == "# discs\r\nSaga (Disc 1).chd\r\nSaga (Disc 2).chd\r\nSaga (Disc 3).chd",
            "the playlist lists the new files");
    require(read(lib.backups / "PS1" / "Saga" / "Saga.m3u") == list, "the old playlist is kept");
    require(read(saga / "Saga (Disc 2).chd") == "already", "a converted disc is left alone");
    lib.require_catalog(game.game_id, saga / "Saga.m3u", "ps1");
    require(!lib.offers("Saga"), "nothing left to convert");
}

void test_refusals(const Library& lib) {
    const auto iso = lib.games / "PSP" / "Plane.iso";
    write(iso, kIso);
    lib.add_meta("PSP/Plane.json", "Plane");
    const auto plane = lib.find("Plane");

    use_chdman(lib.root, "echo 'Error: bad sector' >&2\nexit 1\n");
    lib.require_untouched(plane, "bad sector");
    use_chdman(lib.root, "[ \"$1\" = verify ] && exit 1\n" + std::string(kFakeChdman));
    lib.require_untouched(plane, "damaged");
    use_chdman(lib.root, "[ \"$1\" = verify ] && exit 0\ncp \"$4\" \"$6\"\n");
    require(!lib.convert(plane).ok, "arguments as expected");
    lib.require_untouched(plane, "not get any smaller");
    use_chdman(lib.root, kFakeChdman);

    auto inside = lib;
    inside.options.backup_root = lib.games / "old";
    require(!find_convertible_games(inside.options).problem.empty(), "backups inside Games");
    inside.require_untouched(plane, "outside the Games folder");

    write(lib.backups / "PSP" / "Plane.iso", "earlier");
    lib.require_untouched(plane, "already a backup");
    fs::remove(lib.backups / "PSP" / "Plane.iso");

    write(iso, kIso + "tail");
    lib.require_untouched(plane, "not a whole disc");
    write(iso, kIso);

    // Its .chd takes a name that a playlist elsewhere hides, so the swap must be undone.
    write(lib.games / "PS1" / "Set" / "Set.m3u", "Plane.chd\n");
    write(lib.games / "PS1" / "Set" / "Plane.chd", "disc");
    lib.add_meta("PS1/Set/Set.json", "Set");
    lib.require_untouched(plane, "did not pick up");
    fs::remove_all(lib.games / "PS1" / "Set");

    // And the other way round: converting a playlist's disc hides a game of that name.
    write(lib.games / "PS1" / "Duo" / "Duo.m3u", "Bats.cue\n");
    write(lib.games / "PS1" / "Duo" / "Bats.cue", "FILE \"Bats.bin\" BINARY\n");
    write(lib.games / "PS1" / "Duo" / "Bats.bin", kTrack);
    lib.add_meta("PS1/Duo/Duo.json", "Duo");
    lib.require_untouched(lib.find("Duo"), "hide another game");
    fs::remove_all(lib.games / "PS1" / "Duo");

    // Two cue sheets for one track.
    for (const std::string name : {"One", "Two"}) {
        write(lib.games / "PS1" / "Twins" / (name + ".cue"), "FILE \"both.bin\" BINARY\n");
        lib.add_meta("PS1/Twins/" + name + ".json", name);
    }
    write(lib.games / "PS1" / "Twins" / "both.bin", kTrack);
    lib.require_untouched(lib.find("One"), "Another game uses both.bin");
    fs::remove_all(lib.games / "PS1" / "Twins");

    // Stop at every point where it asks.
    for (int stop_at = 1;; ++stop_at) {
        require(stop_at < 50, "it finishes at some point");
        const auto before = snapshot(lib.root / "ROMS");
        int calls = 0;
        const auto report = convert_games(
            {plane}, lib.options, [&](const DiscConvertProgress&) { return ++calls < stop_at; });
        if (report.games[0].ok) {
            require(stop_at > 3, "there were places to stop");
            break;
        }
        require(report.cancelled, "stopped: " + report.games[0].message);
        require(snapshot(lib.root / "ROMS") == before, "stopping changes nothing");
    }
    lib.require_catalog(plane.game_id, lib.games / "PSP" / "Plane.chd", "psp");
}

/** Backups on another disk are copied, and the originals removed only at the end. */
void test_other_disk(const Library& lib) {
    const fs::path shm = "/dev/shm";
    std::error_code ec;
    if (!fs::is_directory(shm, ec) || fs::space(shm, ec).capacity == fs::space(lib.root, ec).capacity) {
        std::cout << "no second disk: that test is skipped\n";
        return;
    }
    const auto other = shm / lib.root.filename();
    struct Remove {
        fs::path path;
        ~Remove() {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    } remove{other};
    auto far = lib;
    far.options.backup_root = other;
    write(lib.games / "PSP" / "Far.iso", kIso);
    lib.add_meta("PSP/Far.json", "Far");
    const auto game = far.find("Far");

    write(lib.games / "PS1" / "Set" / "Set.m3u", "Far.chd\n");
    write(lib.games / "PS1" / "Set" / "Far.chd", "disc");
    lib.add_meta("PS1/Set/Set.json", "Set");
    far.require_untouched(game, "did not pick up");
    require(snapshot(other).empty(), "no backup left behind");
    fs::remove_all(lib.games / "PS1" / "Set");

    const auto outcome = far.convert(game);
    require(outcome.ok, "backing up to another disk: " + outcome.message);
    require(read(other / "PSP" / "Far.iso") == kIso, "copied there");
    for (const auto& entry : fs::directory_iterator(lib.games / "PSP")) {
        require(entry.path().extension() == ".chd", "left over: " + entry.path().string());
    }
}

/** The real program, if there is one. */
void test_real_chdman(const Library& lib) {
    fs::remove(lib.root / "bin" / "chdman");
    const auto tool = find_program({"chdman"});
    if (!tool) {
        std::cout << "chdman is not installed: that test is skipped\n";
        return;
    }
    write(lib.games / "PS1" / "Real" / "Real.cue",
          "FILE \"r.bin\" BINARY\n  TRACK 01 MODE2/2352\n    INDEX 01 00:00:00\n");
    write(lib.games / "PS1" / "Real" / "r.bin", kTrack);
    lib.add_meta("PS1/Real/Real.json", "Real");
    write(lib.games / "PSP" / "RealP.iso", kIso);
    lib.add_meta("PSP/RealP.json", "RealP");
    write(lib.games / "PS2" / "RealC.iso", kIso);
    lib.add_meta("PS2/RealC.json", "RealC");
    auto cd = lib.find("RealC");
    cd.kind = DiscKind::Cd;
    double most = 0;
    const auto report = convert_games(
        {lib.find("Real"), lib.find("RealP"), cd}, lib.options, [&](const DiscConvertProgress& at) {
            require(at.done >= most - 1e-9 && at.done <= 1 + 1e-9, "progress only goes up");
            most = std::max(most, at.done);
            return true;
        });
    for (const auto& game : report.games) {
        require(game.ok, "real chdman: " + game.display_name + ": " + game.message);
    }
    const auto out = lib.root / "out";
    fs::create_directories(out);
    require(run_program({tool->string(), "extractdvd", "-i", (lib.games / "PSP" / "RealP.chd").string(),
                         "-o", (out / "p.iso").string()}) == 0 && read(out / "p.iso") == kIso,
            "a PSP disc comes back the same");
    require(run_program({tool->string(), "extractcd", "-i",
                         (lib.games / "PS1" / "Real" / "Real.chd").string(), "-o",
                         (out / "r.cue").string(), "-ob", (out / "r.bin").string()}) == 0
                && read(out / "r.bin") == kTrack,
            "a PS1 disc comes back the same");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-disc-convert-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        const auto home = root / "home";
        fs::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        require(GameMetaStore::default_path().string().rfind(home.string(), 0) == 0,
                "the metadata store is in the throwaway home");
        for (const char* core : {"pcsx_rearmed", "pcsx2", "ppsspp"}) {
            write(home / ".config/retroarch/cores" / (std::string(core) + "_libretro.so"), "");
        }
        // Or every scan would look into the emulators this machine has.
        const auto emulator = home / "Ryujinx";
        write(emulator, "#!/bin/sh\nexit 0\n");
        fs::permissions(emulator, fs::perms::owner_all);
        ::setenv("ARCHSTREAMER_RYUJINX", emulator.c_str(), 1);
        ::setenv("ARCHSTREAMER_YUZU", emulator.c_str(), 1);
        ::setenv("PATH", ((root / "bin").string() + ":/usr/bin:/bin").c_str(), 1);
        use_chdman(root, kFakeChdman);
        Library lib{root};
        fs::create_directories(lib.games);
        test_backup_root();
        test_psp_chd_is_psp();
        test_iso(lib);
        test_cue_and_playlist(lib);
        test_refusals(lib);
        test_other_disk(lib);
        test_real_chdman(lib);
        std::cout << "disc conversion tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
