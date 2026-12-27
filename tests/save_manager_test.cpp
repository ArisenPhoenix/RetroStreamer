// Listing and deleting saves for every save format, in a throwaway home directory.
// Links only archstreamer_catalog.
#include "common/dlc_paths.hpp"
#include "common/game_identity.hpp"
#include "host/catalog/catalog_ops.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/save_manager.hpp"
#include "host/catalog/saves/save_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

using namespace archstreamer;
namespace fs = std::filesystem;

namespace {

constexpr const char* kTitleId = "0100abcd12340000";
constexpr const char* kOtherTitleId = "0100abcd56780000";

void require(bool ok, const std::string& what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

template <typename Call>
void require_refused(Call&& call, const std::string& what) {
    try {
        call();
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::runtime_error("not refused: " + what);
}

void write(const fs::path& path, const std::string& bytes) {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << bytes;
}

std::string gci(const std::string& code, const std::string& name) {
    std::string bytes(0x40, '\0');
    bytes.replace(0, code.size(), code);
    bytes.replace(8, name.size(), name);
    return bytes;
}

/** Ryujinx stores the title id as a little-endian number at the start of ExtraData. */
std::string extra_data(std::uint64_t title_id) {
    std::string bytes(16, '\0');
    for (int i = 0; i < 8; ++i) {
        bytes[i] = static_cast<char>(title_id >> (8 * i));
    }
    return bytes;
}

void add_game(GameMetaStore& meta, const std::string& id, const std::string& system,
              const std::string& name, const std::string& version = {}) {
    GameMetaRecord row;
    row.game_id = id;
    row.system_key = system;
    row.display_name = name;
    row.canonical_name = name;
    row.version = version;
    row.content_stem = catalog_content_stem_for(name, version);
    require(meta.upsert(row), "add " + id);
    meta.rebuild_standard_aliases(row);
}

const fs::path kBis = fs::path("ryujinx") / "xdg-config" / "Ryujinx" / "bis" / "user";
const fs::path kYuzuSave = fs::path("yuzu") / "xdg-data" / "yuzu" / "nand" / "user" / "save";
const fs::path kDolphin = fs::path("saves") / "dolphin-emu" / "User";

void make_saves(const fs::path& user) {
    write(user / "switch" / "saves" / "kart racer" / "main.bin", std::string(10, 'a'));
    write(user / "switch" / "saves" / "kart racer" / ".title_id", "not counted");
    write(user / "switch" / "saves" / kTitleId / "main.bin", std::string(20, 'a'));
    write(user / "switch" / "saves" / "town" / "console" / "main.dat", std::string(5, 'a'));
    write(user / "switch" / "saves" / "town" / "console" / "Resident0" / "mail.dat", std::string(2, 'a'));
    fs::create_directories(user / "switch" / "saves" / "empty");
    write(user / "switch" / "addons" / "kart racer" / "dlc", "x");
    write(user / kYuzuSave / "0" / "hash" / "0100ABCD12340000" / "main.bin", "x");
    write(user / kYuzuSave / "0" / "hash" / "0100ABCD56780000" / "main.bin", "x");
    write(user / kBis / "save" / "01" / "ExtraData0", extra_data(0x0100abcd12340000));
    write(user / kBis / "saveMeta" / "01" / "meta", "x");
    write(user / kBis / "save" / "02" / "ExtraData0", extra_data(0x0100abcd56780000));
    write(user / "ryujinx" / "xdg-config" / "Ryujinx" / "games" / kOtherTitleId / "gui"
              / "metadata.json", R"({"title":"Kart Racer \n"})");

    write(user / "saves" / "mGBA" / "Creature Green.srm", std::string(30, 'a'));
    write(user / "saves" / "mGBA" / "Creature Green.rtc", std::string(4, 'a'));
    write(user / "saves" / "mGBA" / "Creature Green.txt", "not a save");
    write(user / "saves" / "mGBA" / "Hopper v1.1.srm", std::string(31, 'a'));
    write(user / "saves" / "Gambatte" / "Unknown Cart.srm", std::string(32, 'a'));
    write(user / "saves" / "loose.dsv", std::string(33, 'a'));
    for (const char* ending : {".state", ".state1", ".state.auto", ".state.png", " II.state",
                               " II.state.png", ".hack.state"}) {
        write(user / "states" / (std::string("Creature Green") + ending), "x");
    }
    write(user / "states" / "Unknown Cart.state", "x");

    write(user / kDolphin / "GC" / "USA" / "Card A" / "01-GAAE-Space.gci", gci("GAAE", "Space"));
    write(user / kDolphin / "GC" / "USA" / "Card A" / "01-GAAE-Space2.gci", gci("GAAE", "Space 2"));
    write(user / kDolphin / "GC" / "USA" / "Card A" / "01-GBBE-Boats.gci", gci("GBBE", ""));
    write(user / kDolphin / "GC" / "SRAM.raw", "not a save");
    write(user / kDolphin / "Wii" / "title" / "00010000" / "52434345" / "data" / "save.bin",
          std::string(40, 'a'));
    write(user / kDolphin / "Wii" / "title" / "00000001" / "00000002" / "data" / "system", "x");

    write(user / "pcsx2" / "memcards" / "Mcd001.ps2", "card");
}

std::vector<std::string> listed(const fs::path& root, const std::string& user,
                                const std::string& system = {}) {
    std::vector<std::string> out;
    for (const auto& game : list_save_games(root, user, system)) {
        out.push_back(game.username + " " + game.game_key + " = " + game.system_label + " / "
            + game.display_name + " / " + std::to_string(game.bytes) + " / " + game.catalog_game_id
            + (game.save_stem_mismatch ? " / expected " + game.expected_save_stem : ""));
    }
    std::sort(out.begin(), out.end());
    return out;
}

void require_listed(const std::vector<std::string>& found, const std::vector<std::string>& wanted,
                    const std::string& what) {
    if (found == wanted) {
        return;
    }
    std::string text = what + ", found:";
    for (const auto& line : found) {
        text += "\n  " + line;
    }
    throw std::runtime_error(text);
}

const std::vector<std::string> kAnna{
    "anna file:Gambatte/Unknown Cart.srm = Game Boy / Color / Unknown Cart / 32 / ",
    "anna file:loose.dsv = Nintendo DS / loose / 33 / ",
    "anna file:mGBA/Creature Green.srm = Game Boy Advance / Creature Green / 34 / gba-green",
    "anna file:mGBA/Hopper v1.1.srm = Game Boy Advance / Hopper v1.1 / 31 / gba-hopper / expected Hopper (1.1)",
    "anna gamecube:gci:GAAE = GameCube / Space / 128 / gc-space",
    "anna gamecube:gci:GBBE = GameCube / Boats / 64 / ",
    "anna gamecube:id:gc-played = GameCube / Played Once / 0 / gc-played",
    "anna ps2:id:ps2-racer = PlayStation 2 / Racer Two / 0 / ps2-racer",
    "anna switch:0100abcd12340000 = Nintendo Switch / Legacy Switch [0100abcd12340000] / 20 / ",
    "anna switch:kart racer = Nintendo Switch / Kart Racer / 10 / ",
    "anna switch:town = Nintendo Switch / town / 7 / ",
    "anna wii:title:00010000/52434345 = Wii / RCCE / 40 / wii-racket",
};

/** The full list without the keys that were deleted. */
std::vector<std::string> anna_without(const std::vector<std::string>& keys) {
    auto out = kAnna;
    std::erase_if(out, [&](const std::string& line) {
        return std::any_of(keys.begin(), keys.end(), [&](const std::string& key) {
            return line.rfind("anna " + key + " = ", 0) == 0;
        });
    });
    require(out.size() + keys.size() == kAnna.size(), "each deleted key was listed before");
    return out;
}

void test_listing(const fs::path& root) {
    require_listed(listed(root, "anna"), kAnna, "all of anna's saves");
    require(listed(root, {}).size() == 2 * kAnna.size() - 2,
            "both users (ben never played two of the games), template left out");
    require(listed(root, "anna", "gamecube").size() == 3, "one system only");
    require(listed(root, "anna", "gbc") == listed(root, "anna", "gb-gbc"), "gb and gbc are one group");
    require(listed(root, "template").empty(), "template is never listed");
    require((list_save_users(root) == std::vector<std::string>{"anna", "ben"}), "users");
    require((list_save_systems(root, "anna")
             == std::vector<std::string>{
                 "gb-gbc", "gba", "gamecube", "nds", "switch", "ps2", "wii"}),
            "systems, by label");
    require(list_ps2_memcard_images(root).size() == 2, "memory cards that exist");
    require(user_has_mismatched_save_for_game(root, "anna", "gba-hopper"), "misnamed save");
    require(!user_has_mismatched_save_for_game(root, "anna", "gba-green"), "well named save");
    // Listing taught the metadata store the disc code and the Switch title id.
    GameMetaStore meta;
    require(meta.resolve("gaae", "gamecube").has_value(), "disc code learned");
    require(meta.resolve(kOtherTitleId, "switch").has_value(), "title id learned");
}

void test_deleting_one_game(const fs::path& root) {
    const auto user = root / "anna";
    std::vector<std::string> gone;
    const auto drop = [&](const std::string& key) {
        delete_save_game(root, "anna", key);
        gone.push_back(key);
        require_listed(listed(root, "anna"), anna_without(gone), "after deleting " + key);
    };

    drop("switch:kart racer");
    require(!fs::exists(user / "switch" / "addons" / "kart racer"), "its add-ons go too");
    require(fs::exists(user / kBis / "save" / "01"), "a named save leaves Ryujinx alone");
    drop(std::string("switch:") + kTitleId);
    require(!fs::exists(user / kBis / "save" / "01") && !fs::exists(user / kBis / "saveMeta" / "01"),
            "the Ryujinx copy goes too");
    require(fs::exists(user / kBis / "save" / "02"), "another title's Ryujinx save stays");
    require(!fs::exists(user / kYuzuSave / "0" / "hash" / "0100ABCD12340000"), "the Yuzu copy goes");
    require(fs::exists(user / kYuzuSave / "0" / "hash" / "0100ABCD56780000"), "another title stays");

    drop("file:mGBA/Creature Green.srm");
    require(!fs::exists(user / "saves" / "mGBA" / "Creature Green.rtc"), "its clock file goes too");
    std::vector<std::string> states;
    for (const auto& entry : fs::directory_iterator(user / "states")) {
        states.push_back(entry.path().filename().string());
    }
    std::sort(states.begin(), states.end());
    require_listed(states,
                   {"Creature Green II.state", "Creature Green II.state.png",
                    "Creature Green.hack.state", "Unknown Cart.state"},
                   "only its own states go, not those of games whose name starts the same");

    drop("gamecube:gci:GAAE");
    require(fs::exists(user / kDolphin / "GC" / "USA" / "Card A" / "01-GBBE-Boats.gci"),
            "another disc's save stays");
    drop("gamecube:id:gc-played");
    drop("wii:title:00010000/52434345");
    require(fs::exists(user / kDolphin / "Wii" / "title" / "00000001"), "Wii system data stays");
    drop("ps2:id:ps2-racer");
    require(fs::exists(user / "pcsx2" / "memcards" / "Mcd001.ps2"), "the shared card stays");

    for (const char* key : {"", "switch", "switch:", "gamecube:x", "wii:x", "ps2:Mcd001", "ps2:..", "disk:x"}) {
        require_refused([&] { delete_save_game(root, "anna", key); }, key);
    }
    require_refused([&] { delete_save_game(root, "template", "file:x.srm"); }, "template");
    require_refused([&] { delete_save_game(root, "../anna", "file:x.srm"); }, "a path as username");
}

void test_deleting_one_system(const fs::path& root) {
    const auto user = root / "ben";
    const auto keeps = [&](const std::string& system, std::size_t removed) {
        auto rest = listed(root, "ben");
        const auto doomed = listed(root, "ben", system);
        std::erase_if(rest, [&](const std::string& line) {
            return std::find(doomed.begin(), doomed.end(), line) != doomed.end();
        });
        require(delete_save_system(root, "ben", system) == removed, system + " count");
        require_listed(listed(root, "ben"), rest, "after clearing " + system);
    };
    keeps("gamecube", 2);
    require(fs::exists(user / kDolphin / "GC" / "SRAM.raw"), "console settings stay");
    keeps("switch", 3);
    require(fs::is_empty(user / "switch" / "saves") && fs::is_empty(user / kBis / "save")
                && !fs::exists(user / kBis / "saveMeta"),
            "Switch folders are emptied and kept");
    keeps("ps2", 0);
    require(fs::is_empty(user / "pcsx2" / "memcards"), "the memory cards go with the system");
    keeps("gba", 2);
    keeps("wii", 1);
    require_refused([&] { delete_save_system(root, "ben", ""); }, "no system");
    require_refused([&] { delete_save_system(root, "template", "gba"); }, "template");
}

void test_users(const fs::path& root) {
    const auto profile = create_save_user(root, "cleo");
    require(profile.user_directory == root / "cleo" && fs::is_directory(root / "cleo"), "create");
    require(fs::exists(root / "cleo" / "credentials.json"), "default credentials");
    require_refused([&] { create_save_user(root, "cleo"); }, "a name in use");
    for (const char* name : {"", "template", "..", "a/b"}) {
        require_refused([&] { create_save_user(root, name); }, name);
        require_refused([&] { delete_save_user(root, name); }, name);
    }
    require(!fs::exists(root / "template"), "the template has left the users");
    require(fs::is_directory(user_template_directory() / "saves"), "for its own place");
}

/** Renaming a game takes its saves and its add-ons along. */
void test_renaming_a_game(const fs::path& root) {
    GameMetaStore meta;
    GameMetaRecord row;
    row.system_key = "switch";
    row.display_name = "Saga, The - Second Part";
    row.version = "1.4";
    row = recompute_game_meta_identity(row);
    require(meta.upsert(row), "add the game");

    CatalogFsOptions options;
    options.save_root = root / "saves";
    options.art_root = root / "Art";
    options.dlc_root = root / "DLC";
    const auto saves = options.save_root / "anna" / "switch" / "saves";
    write(saves / "Saga, The - Second Part (1.4)" / "main", "progress");
    const auto files = options.save_root / "anna" / "saves";
    write(files / "Saga, The - Second Part (1.4).srm", "progress");
    const std::string update = " [0100ABCD12340800][v1.4][UPD].nsp";
    const auto old_folder = catalog_dlc_game_directory(options.dlc_root, "switch", row.game_id);
    write(old_folder / ("Saga, The - Second Part" + update), "update");
    write(old_folder / "Extra Costumes [0100ABCD12341001][DLC].nsp", "dlc");
    write(old_folder / "manifest.json",
          R"({"nsps":["Saga, The - Second Part)" + update + R"(","Extra Costumes [0100ABCD12341001][DLC].nsp"]})");

    auto edited = row;
    edited.display_name = "The Saga - Second Part";
    const auto result = apply_game_meta_edit(meta, row.game_id, edited, options);
    require(result.ok, "rename: " + result.message);

    const auto folder = catalog_dlc_game_directory(options.dlc_root, "switch", result.new_game_id);
    require(fs::exists(folder / ("The Saga - Second Part" + update)), "the update has the new name");
    require(fs::exists(folder / "Extra Costumes [0100ABCD12341001][DLC].nsp"), "a DLC with its own name keeps it");
    std::ifstream in(folder / "manifest.json");
    const std::string manifest{std::istreambuf_iterator<char>(in), {}};
    require(manifest.find("\"The Saga - Second Part" + update) != std::string::npos
                && manifest.find("Saga, The") == std::string::npos
                && manifest.find("Extra Costumes") != std::string::npos,
            "the manifest lists the files as they are now called");
    require(fs::exists(saves / "The Saga - Second Part (1.4)" / "main"), "the save has the new name");
    require(fs::exists(files / "The Saga - Second Part (1.4).srm"), "and so has a plain save file, capitals included");
}

std::string read(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

/** A .sav brought along from another emulator becomes the .srm, but never replaces a save. */
void test_sav_from_elsewhere(const fs::path& root) {
    const saves::SaveUser user{"anna", root};
    const auto folder = root / "saves";
    const auto launch = [&](const std::string& stem, const std::string& system) {
        saves::file_saves().before_launch(user, {stem, {}, system});
        return fs::exists(folder / (stem + ".srm")) ? read(folder / (stem + ".srm")) : "none";
    };
    const std::string blank(64, '\xff');

    write(folder / "New.sav", "progress");
    require(launch("New", "gba") == "progress", "a .sav is used when there is no .srm");
    require(read(folder / "New.sav") == "progress", "and stays where it was");
    write(folder / "New.srm", "more progress");
    require(launch("New", "gba") == "more progress", "a real .srm is never replaced");

    write(folder / "Blank.sav", "progress");
    write(folder / "Blank.srm", blank);
    require(launch("Blank", "gbc") == "progress", "a blank .srm is replaced");
    write(folder / "Zeros.sav", "progress");
    write(folder / "Zeros.srm", std::string(64, '\0'));
    require(launch("Zeros", "gb") == "progress", "so is one of zeros");
    write(folder / "Both.sav", blank);
    require(launch("Both", "gba") == "none", "a blank .sav is not worth copying");

    write(folder / "Sixty.sav", "progress");
    require(launch("Sixty", "n64") == "none", "other systems lay their .srm out differently");
    write(folder / "other game.sav", "progress");
    require(launch("Other Game", "gba") == "none", "only a .sav of exactly this name is taken");
    for (const auto& entry : fs::directory_iterator(folder)) {
        require(entry.path().extension() != ".part", "nothing half done is left");
    }
}

/** Dolphin changed its folder: what is in the new one counts, the old one fills the gaps. */
void test_dolphin_folders(const fs::path& root) {
    const auto user = root / "dora";
    const auto card = fs::path("GC") / "USA" / "Card A";
    const auto now = user / "saves" / "User";
    const auto before = user / kDolphin;
    write(now / card / "01-GAAE-Space.gci", gci("GAAE", "Space") + "progress");
    write(before / card / "01-GAAE-Space.gci", gci("GAAE", "Space"));
    write(before / card / "01-GBBE-Boats.gci", gci("GBBE", "Boats"));
    write(now / "GC" / "SRAM.raw", "not a save");
    require_listed(listed(root, "dora"),
                   {"dora gamecube:gci:GAAE = GameCube / Space / 72 / gc-space",
                    "dora gamecube:gci:GBBE = GameCube / Boats / 64 / "},
                   "GameCube saves in both folders");
    for (const auto& game : list_save_games(root, "dora", "gamecube")) {
        require(game.primary_path.string().rfind((game.game_key == "gamecube:gci:GAAE" ? now : before).string(), 0) == 0,
                "the path is that of the save in use");
    }
    delete_save_game(root, "dora", "gamecube:gci:GAAE");
    require_listed(listed(root, "dora"), {"dora gamecube:gci:GBBE = GameCube / Boats / 64 / "},
                   "the older copy does not come back as the save");
    require(fs::exists(now / "GC" / "SRAM.raw"), "console settings stay");
    delete_save_game(root, "dora", "gamecube:gci:GBBE");

    const auto titles = fs::path("Wii") / "title";
    const auto racket = titles / "00010000" / "52434345";
    write(now / racket / "data" / "save.bin", "progress");
    write(before / racket / "data" / "save.bin", "old");
    write(before / titles / "00010000" / "52424245" / "data" / "save.bin", "older");
    write(now / titles / "00000001" / "00000002" / "data" / "system", "x");
    const std::string left = "dora wii:title:00010000/52424245 = Wii / RBBE / 5 / ";
    require_listed(listed(root, "dora"),
                   {left, "dora wii:title:00010000/52434345 = Wii / RCCE / 8 / wii-racket"},
                   "Wii saves in both folders");
    for (const char* key : {"wii:title:", "wii:title:00010000", "wii:title:00010000/", "wii:title:../../../GC",
                            "wii:title:00010000/52434345/data"}) {
        require_refused([&] { delete_save_game(root, "dora", key); }, key);
    }
    delete_save_game(root, "dora", "wii:title:00010000/52434345");
    require_listed(listed(root, "dora"), {left}, "the older Wii copy does not come back either");
    require(fs::exists(now / titles / "00000001"), "Wii system data stays");
}

/** A save whose name says little still finds its game, by the code on the disc. */
void test_disc_codes(const fs::path& root) {
    const auto add_disc = [&](const std::string& id, const std::string& system, const std::string& file,
                              const std::string& code, std::size_t start) {
        std::string image(start + 0x100, '\0');
        if (start == 0x58) {
            image.replace(0, 4, "RVZ\x01");
        } else if (start != 0) {
            image.replace(0, 4, "WBFS");
            image[8] = 9;
        }
        image.replace(start, 4, code);
        image.replace(start + (system == "wii" ? 0x18 : 0x1c), 4,
                      system == "wii" ? "\x5d\x1c\x9e\xa3" : "\xc2\x33\x9f\x3d");
        write(root / "Games" / file, image);
        GameMetaStore meta;
        GameMetaRecord row;
        row.game_id = id;
        row.system_key = system;
        row.display_name = fs::path(file).stem().string();
        row.content_path = (root / "Games" / file).string();
        require(meta.upsert(row), "add " + id);
    };
    add_disc("gc-brawl", "gamecube", "Super Brawl Deluxe.iso", "GDDE", 0);
    add_disc("gc-golf", "gamecube", "Golf Trip.rvz", "GEEE", 0x58);
    add_disc("wii-sky", "wii", "Sky Islands.wbfs", "RSSE", 0x200);
    add_disc("gc-twin-1", "gamecube", "Twin One.iso", "GTTE", 0);
    add_disc("gc-twin-2", "gamecube", "Twin Two.iso", "GTTE", 0);
    record_live_user_games({{"dan", "gc-brawl", "gamecube"}});

    const auto folder = root / "saves" / "dan" / "saves" / "User";
    const auto card = folder / "GC" / "USA" / "Card A";
    write(card / "01-GDDE-Brawl.gci", gci("GDDE", "Brawl0110290334"));
    write(card / "01-GEEE-x.gci", gci("GEEE", "x"));
    write(card / "01-GTTE-Mystery.gci", gci("GTTE", "Mystery"));
    write(folder / "Wii" / "title" / "00010000" / "52535345" / "data" / "save.bin", "abc");
    require_listed(listed(root / "saves", "dan"),
                   {"dan gamecube:gci:GDDE = GameCube / Super Brawl Deluxe / 64 / gc-brawl",
                    "dan gamecube:gci:GEEE = GameCube / Golf Trip / 64 / gc-golf",
                    "dan gamecube:gci:GTTE = GameCube / Mystery / 64 / ",
                    "dan wii:title:00010000/52535345 = Wii / Sky Islands / 3 / wii-sky"},
                   "each game once, under its own name");
}

/** States have two endings, and names can differ in capitals only. */
void test_renaming_files(const fs::path& root) {
    const saves::SaveUser user{"anna", root};
    write(root / "saves" / "Town.srm", "current");
    write(root / "saves" / "town.srm", "older");
    write(root / "saves" / "Town.rtc", "clock");
    write(root / "saves" / "Town II.srm", "another game");
    for (const char* name : {"Town.state", "Town.state1", "Town.state.auto", "Town.state.png", "Town II.state"}) {
        write(root / "states" / name, "x");
    }
    std::vector<std::string> effects;
    saves::file_saves().rename(user, "Town", "Village", effects);
    require(read(root / "saves" / "Village.srm") == "current", "the save in use gets the new name");
    require(read(root / "saves" / "town.srm") == "older", "the other one is not lost");
    require(fs::exists(root / "saves" / "Village.rtc"), "the clock goes along");
    require(fs::exists(root / "saves" / "Town II.srm") && fs::exists(root / "states" / "Town II.state"),
            "a longer name is another game");
    for (const char* name : {"Village.state", "Village.state1", "Village.state.auto", "Village.state.png"}) {
        require(fs::exists(root / "states" / name), std::string("state: ") + name);
    }
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-save-manager-test-"
         + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto home = root / "home";
    const auto saves = root / "saves";
    int result = 0;
    try {
        // Everything below finds its databases through these.
        fs::create_directories(home);
        fs::create_directories(root / "run");
        ::setenv("HOME", home.c_str(), 1);
        ::setenv("XDG_RUNTIME_DIR", (root / "run").c_str(), 1);
        require(GameMetaStore::default_path().string().rfind(home.string(), 0) == 0,
                "the metadata store is in the throwaway home");
        {
            GameMetaStore meta;
            require(meta.ready(), "metadata store");
            add_game(meta, "gba-green", "gba", "Creature Green");
            add_game(meta, "gba-hopper", "gba", "Hopper", "1.1");
            add_game(meta, "gc-space", "gamecube", "Space");
            add_game(meta, "gc-played", "gamecube", "Played Once");
            add_game(meta, "wii-racket", "wii", "RCCE");
            add_game(meta, "ps2-racer", "ps2", "Racer Two");
            add_game(meta, "switch-kart", "switch", "Kart Racer");
        }
        make_saves(saves / "anna");
        make_saves(saves / "ben");
        make_saves(saves / "template");
        record_live_user_games({{"anna", "ps2-racer", "ps2"}, {"anna", "gc-played", "gamecube"}});

        test_listing(saves);
        test_deleting_one_game(saves);
        test_deleting_one_system(saves);
        test_users(saves);
        test_renaming_a_game(root / "rename");
        test_sav_from_elsewhere(root / "sav");
        test_renaming_files(root / "files");
        test_dolphin_folders(root / "dolphin");
        test_disc_codes(root / "discs");
        std::cout << "save manager tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
