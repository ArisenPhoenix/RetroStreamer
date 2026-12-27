// Registering games from a path, in a throwaway home and library.
// Links only archstreamer_catalog.
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_import.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/game_recognition.hpp"

#include "host/emulators/archive_tool.hpp"

#include <nlohmann/json.hpp>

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

std::size_t file_count(const fs::path& root) {
    std::size_t count = 0;
    for (const auto& entry : fs::recursive_directory_iterator(root)) {
        count += entry.is_regular_file() ? 1 : 0;
    }
    return count;
}

struct Fixture {
    fs::path root;
    fs::path inbox = root / "inbox";
    fs::path games = root / "ROMS" / "Games";
    fs::path meta = root / "ROMS" / "Meta";
    GameImportOptions options{games, {}, {}, false};

    GameImportRequest suggest(const fs::path& path) const {
        const auto found = recognise_games({path}, options).games;
        require(found.size() == 1, "one game in " + path.string());
        return found.front();
    }

    GameImportPlan plan(const GameImportRequest& request) const {
        return GameImportContext(options).plan({request}).front();
    }

    void require_registered(const GameImportRequest& request, const fs::path& at) const {
        const auto report = register_games({request}, options);
        require(report.games.size() == 1 && report.games[0].ok,
                "register " + at.string() + ": " + report.games[0].message);
        require(report.games[0].catalog_path == at,
                "registered at " + report.games[0].catalog_path.string());
        GameMetaStore store;
        const auto row = store.find_by_content_path(at.string());
        require(row.has_value(), "in the database: " + at.string());
        require(scan_game_catalog(games).contains(row->game_id), "hosted: " + at.string());
    }

    void require_problem(const GameImportRequest& request, const std::string& text) const {
        const auto before = file_count(root);
        const auto report = register_games({request}, options);
        require(!report.games[0].ok && report.games[0].message.find(text) != std::string::npos,
                "expected \"" + text + "\", got: " + report.games[0].message);
        require(file_count(root) == before, "nothing written after: " + text);
    }
};

void test_suggestions(const Fixture& f) {
    write(f.inbox / "Creature Ruby (USA, Europe) (Rev 2).gba", "ruby");
    const auto ruby = f.suggest(f.inbox / "Creature Ruby (USA, Europe) (Rev 2).gba");
    require(ruby.system_key == "gba", "system from the extension");
    require(ruby.display_name == "Creature Ruby", "name without tags: " + ruby.display_name);
    require(ruby.region == "usa-europe" && ruby.version == "Rev 2", "tags become fields");

    require(read_game_name("Blade [0100ABF008968000][v0]").title_id == "0100ABF008968000", "title id from name");
    require(f.suggest("Plumber (U) [!].smc").region == "usa", "short region tag");
    require(f.suggest("Special Edition (Disc 1).chd").display_name == "Special Edition (Disc 1)",
            "an unknown tag stays");

    require(f.suggest("Racer.iso").system_key.empty(), "an iso could be several systems");
    require(import_systems_for("Racer.iso").size() == 4, "systems for iso");
    require(import_systems_for("Notes.txt").empty(), "no system for txt");
    for (const auto& extension : importable_extensions()) {
        require(is_archive_file("x." + extension) || !import_systems_for("x." + extension).empty(),
                "a system for " + extension);
    }
    require(switch_patch_title_id("0100ABF008968000") == "0100ABF008968800", "patch id");
    require(switch_patch_title_id("0100ABF008968800").empty(), "an update is not a base game");
}

void test_copy(const Fixture& f) {
    const auto source = f.inbox / "Creature Ruby (USA, Europe) (Rev 2).gba";
    auto request = f.suggest(source);
    request.supports_multiplayer = true;
    request.max_players = 4;
    f.require_registered(request, f.games / "GBA" / "Creature Ruby.gba");
    require(read(source) == "ruby", "the original stays");
    const auto meta = nlohmann::json::parse(read(f.meta / "GBA" / "Creature Ruby.json"));
    require(meta["name"] == "Creature Ruby" && meta["system_key"] == "gba"
                && meta["region"] == "usa-europe" && meta["version"] == "rev-2"
                && meta["max_players"] == 4 && meta["modes"]["multi"] == true,
            "Meta fields: " + meta.dump());
    f.require_problem(request, "already");

    request.version = "1.1";
    f.require_registered(request, f.games / "GBA" / "Creature Ruby (1.1).gba");
}

void test_bad_input(const Fixture& f) {
    write(f.inbox / "Good.gba", "good");
    auto request = f.suggest(f.inbox / "Good.gba");
    request.display_name = "Good/Bad";
    f.require_problem(request, "cannot contain /");
    request.display_name = " ";
    f.require_problem(request, "Enter the name");
    request.display_name = "Good";
    request.min_players = 3;
    f.require_problem(request, "Players");
    write(f.inbox / "Racer.iso", "racer");
    f.require_problem(f.suggest(f.inbox / "Racer.iso"), "Choose the system");
    f.require_problem(f.suggest(f.inbox / "Gone.gba"), "no such file");

    // One bad game holds back the good one, and two cards cannot claim one name.
    const auto good = f.suggest(f.inbox / "Good.gba");
    auto report = register_games({good, f.suggest(f.inbox / "Gone.gba")}, f.options);
    require(!report.games[0].ok && !fs::exists(f.games / "GBA" / "Good.gba"), "all or nothing");
    write(f.inbox / "other" / "Good.gba", "good too");
    report = register_games({good, f.suggest(f.inbox / "other" / "Good.gba")}, f.options);
    require(!report.games[0].ok && !report.games[1].ok, "same name twice");
}

void test_several_and_move(Fixture& f) {
    write(f.inbox / "Hopper.gba", "hopper");
    write(f.inbox / "Jumper.gba", "jumper");
    f.options.move_files = true;
    const auto report = register_games(
        {f.suggest(f.inbox / "Hopper.gba"), f.suggest(f.inbox / "Jumper.gba")}, f.options);
    f.options.move_files = false;
    require(report.games[0].ok && report.games[1].ok, "two games at once");
    require(!fs::exists(f.inbox / "Hopper.gba"), "moved");
    require(read(f.games / "GBA" / "Hopper.gba") == "hopper", "moved contents");
}

void test_cancel(const Fixture& f) {
    write(f.inbox / "Slow.gba", std::string(9 * 1024 * 1024, 's'));
    const auto files = file_count(f.root);
    int calls = 0;
    const auto report = register_games(
        {f.suggest(f.inbox / "Slow.gba")}, f.options,
        [&calls](const GameImportProgress&) { return ++calls < 3; });
    require(report.cancelled && !report.games[0].ok, "cancelled");
    require(file_count(f.root) == files, "a cancelled copy leaves nothing behind");
}

void test_in_library(const Fixture& f) {
    // Dropped in by hand with a name the scan refuses, and an extra Meta field.
    write(f.games / "GBA" / "Sub" / "Runner (USA).gba", "runner");
    write(f.meta / "GBA" / "Sub" / "Runner (USA).json", R"({"name": "Runner", "custom": 7})");
    const auto request = f.suggest(f.games / "GBA" / "Sub" / "Runner (USA).gba");
    f.require_registered(request, f.games / "GBA" / "Sub" / "Runner.gba");
    require(!fs::exists(f.games / "GBA" / "Sub" / "Runner (USA).gba"), "renamed, not copied");
    require(!fs::exists(f.meta / "GBA" / "Sub" / "Runner (USA).json"), "Meta renamed with it");
    require(nlohmann::json::parse(read(f.meta / "GBA" / "Sub" / "Runner.json"))["custom"] == 7,
            "unknown Meta fields survive");
    f.require_problem(f.suggest(f.games / "GBA" / "Sub" / "Runner.gba"), "Already registered");
}

void test_entry_whose_file_is_gone(const Fixture& f) {
    fs::remove(f.games / "GBA" / "Jumper.gba");
    write(f.inbox / "Jumper.gba", "jumper again");
    auto request = f.suggest(f.inbox / "Jumper.gba");
    request.region = "japan";
    f.require_problem(request, "file is gone");
    request.region.clear();
    request.max_players = 3;
    f.require_registered(request, f.games / "GBA" / "Jumper.gba");
    GameMetaStore store;
    const auto row = store.find_by_content_path((f.games / "GBA" / "Jumper.gba").string());
    require(store.find_play_modes(row->game_id)->max_players == 3, "new play modes win");
}

void test_multi_file(const Fixture& f) {
    write(f.inbox / "disc" / "Quest.cue",
          "FILE \"track 1.bin\" BINARY\n  TRACK 01 MODE2/2352\nFILE track2.bin BINARY\n");
    write(f.inbox / "disc" / "track 1.bin", "one");
    f.require_problem(f.suggest(f.inbox / "disc" / "Quest.cue"), "missing: track2.bin");
    write(f.inbox / "disc" / "track2.bin", "two");
    f.require_registered(f.suggest(f.inbox / "disc" / "Quest.cue"),
                         f.games / "PS1" / "Quest" / "Quest.cue");
    require(read(f.games / "PS1" / "Quest" / "track 1.bin") == "one", "tracks come along");

    write(f.inbox / "saga" / "Saga.m3u", "Saga (Disc 1).chd\nSaga (Disc 2).chd\n");
    write(f.inbox / "saga" / "Saga (Disc 1).chd", "1");
    write(f.inbox / "saga" / "Saga (Disc 2).chd", "2");
    f.require_registered(f.suggest(f.inbox / "saga" / "Saga.m3u"),
                         f.games / "PS1" / "Saga" / "Saga.m3u");
    f.require_problem(f.suggest(f.games / "PS1" / "Saga" / "Saga (Disc 1).chd"), "part of Saga.m3u");

    write(f.inbox / "Escape.m3u", "../elsewhere.chd\n");
    f.require_problem(f.suggest(f.inbox / "Escape.m3u"), "outside its own folder");
}

void test_switch(const Fixture& f) {
    const auto rom = f.inbox / "Blade [0100ABF008968000][v0].nsp";
    write(rom, "blade");
    auto request = f.suggest(rom);
    f.require_registered(request, f.games / "Switch" / "Blade.nsp");

    request.version = "1.3.2";
    request.switch_addons = true;
    write(f.root / "ROMS" / "DLC" / "pack" / "a.txt", "x");
    request.texture_pack = f.root / "ROMS" / "DLC" / "pack";
    f.require_registered(request, f.games / "Switch" / "Blade (1.3.2).m3m");
    require(read(f.games / "Switch" / "Blade (1.3.2).m3m") ==
                "TITLE_ID=0100ABF008968000\nROM=Blade [0100ABF008968000][v0].nsp\n"
                "PATCH_TITLE_ID=0100ABF008968800\nBASE=Blade\nTEXTURE_PACK=../../DLC/pack\n",
            ".m3m contents: " + read(f.games / "Switch" / "Blade (1.3.2).m3m"));
    int switch_games = 0;
    for (const auto& game : scan_game_catalog(f.games).list().games) {
        switch_games += game.system_key == "switch" ? 1 : 0;
    }
    require(switch_games == 2, "the plain game is still listed beside it");

    request.version = "1.4";
    request.title_id = "0100ABF008968800";
    f.require_problem(request, "update or DLC");
    request.title_id.clear();
    f.require_problem(request, "Enter the title ID");
}

/** A Switch package holding a ticket for @title_id and @bytes of game. */
std::string nsp(const std::string& title_id, std::size_t bytes = 64) {
    const std::string names = title_id + std::string(16, '0') + ".tik" + '\0' + "game.nca" + '\0';
    const auto number = [](std::uint64_t value, int size) {
        std::string out;
        for (int i = 0; i < size; ++i) {
            out.push_back(static_cast<char>(value >> (8 * i)));
        }
        return out;
    };
    return "PFS0" + number(2, 4) + number(names.size(), 4) + number(0, 4)
        + number(0, 8) + number(4, 8) + number(0, 4) + number(0, 4)
        + number(4, 8) + number(bytes, 8) + number(37, 4) + number(0, 4)
        + names + "tick" + std::string(bytes, 'n');
}

void pack(const fs::path& archive, const std::vector<fs::path>& files) {
    std::vector<std::string> argv{find_7z().value().string(), "a", "-bd", archive.string()};
    for (const auto& file : files) {
        argv.push_back(file.string());
    }
    require(run_program(argv) == 0, "pack " + archive.string());
    for (const auto& file : files) {
        fs::remove(file);
    }
}

void test_names() {
    const auto zelda = read_game_name(
        "Tale of Hero, The - Wild (World) (En,Ja,Fr,Zh-Hant,Ko) (v1048576) (v1.8.2) (Update)");
    require(zelda.title == "Tale of Hero, The - Wild" && zelda.region == "world" && zelda.language == "en"
                && zelda.version == "1.8.2" && zelda.update && !zelda.dlc,
            "tags in any order: " + zelda.title);
    require(read_game_name("Pack 1 (World) (DLC) (eShop)").dlc, "DLC tag");
    require(read_game_name("Shiny Pearl v0 - somesitedotcom").title == "Shiny Pearl", "site name dropped");
    require(read_game_name("Kart_ Double (USA) (Disc 1).nkit").title == "Kart - Double (Disc 1)",
            "disc number stays, region goes");
    require(read_game_name("Farm (Special Edition) (USA)").version == "Special Edition", "edition is a version");

    require(title_similarity("Pokemon Legends Z-A", "Pokémon Legends: Z-A") == 1, "same but for spelling");
    require(title_similarity("Creature Rubby", "Creature Ruby") >= 0.85, "a typo is close");
    require(title_similarity("Creature Black", "Creature Black 2") < 0.85, "a sequel is not");
    require(title_similarity("Fantasy V Advance", "Fantasy VI Advance") < 0.85, "nor in roman numbers");
}

void test_headers(const Fixture& f) {
    const auto disc = [&](const std::string& name, std::size_t at, const std::string& text) {
        std::string bytes(0x9000, '\0');
        bytes.replace(0x8001, 5, "CD001");
        bytes.replace(at, text.size(), text);
        write(f.inbox / "discs" / (name + ".iso"), bytes);
        return f.suggest(f.inbox / "discs" / (name + ".iso")).system_key;
    };
    require(disc("a", 0x1c, "\xc2\x33\x9f\x3d") == "gamecube", "GameCube disc");
    require(disc("b", 0x18, "\x5d\x1c\x9e\xa3") == "wii", "Wii disc");
    require(disc("c", 0x8008, "PSP GAME") == "psp", "PSP disc");
    require(disc("d", 0x8008, "PLAYSTATION") == "ps2", "PS2 disc");

    const auto whole = nsp("0100aaaabbbb0000");
    write(f.inbox / "Cut.nsp", whole.substr(0, whole.size() - 1));
    f.require_problem(f.suggest(f.inbox / "Cut.nsp"), "incomplete");
}

void test_archives(const Fixture& f) {
    const auto folder = f.inbox / "packed";
    write(folder / "Packed (USA).gba", std::string(5000, 'p'));
    pack(folder / "Packed.7z", {folder / "Packed (USA).gba"});
    f.require_registered(f.suggest(folder / "Packed.7z"), f.games / "GBA" / "Packed.gba");
    require(read(f.games / "GBA" / "Packed.gba") == std::string(5000, 'p'), "unpacked contents");
    require(fs::exists(folder / "Packed.7z"), "the archive stays");

    write(folder / "Racing (USA).cue", "FILE \"Racing (USA).bin\" BINARY\n");
    write(folder / "Racing (USA).bin", "track");
    pack(folder / "Racing.zip", {folder / "Racing (USA).cue", folder / "Racing (USA).bin"});
    f.require_registered(f.suggest(folder / "Racing.zip"), f.games / "PS1" / "Racing" / "Racing.cue");
    require(read(f.games / "PS1" / "Racing" / "Racing (USA).bin") == "track", "its track too");

    write(folder / "Handheld.nds", "ds");
    pack(folder / "Handheld.zip", {folder / "Handheld.nds"});
    require(f.suggest(folder / "Handheld.zip").member.empty(), "a DS zip is used as it is");

    write(folder / "readme.txt", "hello");
    pack(folder / "Papers.zip", {folder / "readme.txt"});
    require(recognise_games({folder / "Papers.zip"}, f.options).games.empty(), "no game in there");
    write(folder / "Broken.7z", "not an archive");
    const auto broken = recognise_games({folder / "Broken.7z"}, f.options);
    require(broken.games.empty() && broken.notes.size() == 1, "a broken archive is mentioned");
    for (const auto& entry : fs::directory_iterator(f.root / "ROMS")) {
        require(entry.path().filename().string().front() != '.', "no unpacking folder left behind");
    }
}

void test_folder(const Fixture& f) {
    // A game as it is downloaded: packed, with its update and DLC beside it.
    const auto folder = f.inbox / "Tale (World) (Rev 3)";
    const auto game = nsp("0100aaaabbbb0000", 9000);
    write(folder / "Tale (World) (En,Ja) (Rev 3).nsp", game);
    pack(folder / "Tale (World) (En,Ja) (Rev 3).7z", {folder / "Tale (World) (En,Ja) (Rev 3).nsp"});
    write(folder / "Tale (World) (En,Ja) (Rev 3).nsp", game.substr(0, 500)); // Still unpacking.
    write(folder / "Tale (World) (v1.2.0) (Update).nsp", nsp("0100aaaabbbb0800", 10));
    write(folder / "Tale (World) (v1.10.0) (Update).nsp", nsp("0100aaaabbbb0800", 20));
    write(folder / "Tale - Pack 1 (World) (DLC).nsp", nsp("0100aaaabbbb1001", 30));
    pack(folder / "Tale - Pack 1 (World) (DLC).7z", {folder / "Tale - Pack 1 (World) (DLC).nsp"});
    write(folder / "Other (DLC).nsp", nsp("0100ccccdddd1001"));
    write(folder / "notes.html", "x");
    write(folder / "deeper" / "Hidden.gba", "not looked at");

    const auto tool = folder / "Tale - Island Transfer Tool (World) (eShop).nsp";
    write(tool, nsp("0100eeeeaaaa0000"));

    const auto found = recognise_games({folder}, f.options);
    require(found.games.size() == 1, "one game in the folder");
    require(std::any_of(found.notes.begin(), found.notes.end(), [](const auto& note) {
        return note.find("Transfer Tool") != std::string::npos;
    }), "the tool that is left out is mentioned");
    require(f.suggest(tool).title_id == "0100EEEEAAAA0000", "chosen by itself it is offered");
    const auto& request = found.games.front();
    require(request.display_name == "Tale" && request.version == "1.10.0" && request.region == "world",
            "newest update sets the version: " + request.version);
    require(request.title_id == "0100AAAABBBB0000" && request.addons.size() == 2, "update and DLC attached");
    require(!request.member.empty(), "the archive wins over a half unpacked copy");
    require(found.orphan_addons.size() == 1, "DLC for another game stays out");

    std::vector<std::string> steps;
    const auto report = register_games({request}, f.options, [&steps](const GameImportProgress& state) {
        if (steps.empty() || steps.back() != state.step) {
            steps.push_back(state.step);
        }
        require(state.step_done <= state.step_total && state.bytes_done <= state.bytes_total, "progress in range");
        return true;
    });
    require(report.games[0].ok && report.games[0].catalog_path == f.games / "Switch" / "Tale (1.10.0).m3m",
            "register the folder's game: " + report.games[0].message);
    for (const char* step : {"Unpacking the game", "Unpacking DLC 1 of 1", "Copying the update",
                             "Checking the catalog"}) {
        require(std::find(steps.begin(), steps.end(), step) != steps.end(), std::string("step shown: ") + step);
    }
    require(read(f.games / "Switch" / "Tale (World) (En,Ja) (Rev 3).nsp") == game, "the whole game");
    GameMetaStore store;
    const auto row = store.find_by_content_path((f.games / "Switch" / "Tale (1.10.0).m3m").string());
    const auto dlc = f.root / "ROMS" / "DLC" / "Switch" / ("sha256_" + row->game_id.substr(7));
    require(fs::exists(dlc / "Tale [0100AAAABBBB0800][v1.10.0][UPD].nsp")
                && fs::exists(dlc / "Tale [0100AAAABBBB1001][DLC].nsp"),
            "update and DLC under the names the launcher looks for");

    // The library itself has nothing new.
    require(recognise_games({f.games / "Switch"}, f.options).games.empty(), "all registered already");

    auto wrong = request;
    wrong.display_name = "Tale Two";
    wrong.title_id = "0100CCCCDDDD0000";
    f.require_problem(wrong, "for another game");
}

/** A cartridge with these files in its secure partition. */
std::string cartridge(const std::vector<std::string>& names) {
    std::string bytes(0x200, '\0');
    const auto put = [&bytes](std::size_t at, std::uint64_t value) {
        for (int i = 0; i < 4; ++i) {
            bytes[at + i] = static_cast<char>(value >> (8 * i));
        }
    };
    bytes.replace(0x100, 4, "HEAD");
    put(0x104, 1);
    std::string table;
    bytes += "HFS0" + std::string(12 + names.size() * 0x40, '\0');
    for (std::size_t i = 0; i < names.size(); ++i) {
        put(0x200 + 16 + i * 0x40 + 16, table.size());
        table += names[i] + '\0';
    }
    put(0x204, names.size());
    put(0x208, table.size());
    return bytes + table + std::string(5000, 'g');
}

void test_cartridge_of_several_games(const Fixture& f) {
    // Three games, one with an update on the cartridge as well.
    const auto bytes = cartridge({"a.cnmt.nca", "a.nca", "b.cnmt.nca", "c.cnmt.nca", "d.cnmt.nca", "d.tik"});
    require(games_on_cartridge(std::string_view(bytes).substr(0x200)) == 3, "games on a cartridge");
    require(games_on_cartridge("HFS0") == 0, "a cut list");

    const auto folder = f.inbox / "Chronicle I-III Collection (Japan)";
    const auto update = [&](const std::string& name, const std::string& id) {
        write(folder / (name + " (World) (En,Ja) (v65536) (v1.0.1_5) (Update).nsp"), nsp(id, 10));
    };
    write(folder / "Chronicle I-III Collection (Japan).xci", bytes);
    pack(folder / "Chronicle I-III Collection (Japan).7z", {folder / "Chronicle I-III Collection (Japan).xci"});
    update("Chronicle", "0100111100000800");
    update("Chronicle II", "0100111100002800");
    const auto two = recognise_games({folder}, f.options);
    require(two.games.size() == 2 && two.notes.size() == 1 && two.notes[0].find("holds 3 games") != std::string::npos,
            "a game without an update is mentioned");
    update("Chronicle III", "0100111100004800");
    const auto found = recognise_games({folder}, f.options);
    require(found.games.size() == 3 && found.orphan_addons.empty() && found.notes.empty(), "a card per game");
    require(found.games[1].display_name == "Chronicle II" && found.games[1].title_id == "0100111100002000"
                && found.games[1].version == "1.0.1_5" && found.games[1].region == "world"
                && found.games[1].addons.size() == 1,
            "each named after its update: " + found.games[1].display_name + " " + found.games[1].version);

    const auto register_all = [&](const std::vector<GameImportRequest>& requests) {
        const auto report = register_games(requests, f.options, [](const GameImportProgress& state) {
            require(state.step_done <= state.step_total && state.bytes_done <= state.bytes_total, "progress in range");
            return true;
        });
        for (const auto& game : report.games) {
            require(game.ok, "register from a cartridge: " + game.message);
        }
        return report;
    };
    const auto first = register_all({found.games[0], found.games[1]});
    register_all({found.games[2]}); // Later, using the ROM that is there.
    const auto rom = f.games / "Switch" / "Chronicle I-III Collection (Japan).xci";
    require(read(rom) == bytes, "the ROM is stored under its own name");
    require(read(first.games[1].catalog_path).find("TITLE_ID=0100111100002000\n") != std::string::npos
                && read(first.games[1].catalog_path).find("ROM_HAS_SEVERAL_GAMES=1\n") != std::string::npos,
            ".m3m names its game: " + read(first.games[1].catalog_path));
    int chronicles = 0;
    std::size_t roms = 0;
    for (const auto& game : scan_game_catalog(f.games).list().games) {
        chronicles += game.display_name.rfind("Chronicle", 0) == 0 ? 1 : 0;
    }
    for (const auto& entry : fs::directory_iterator(f.games / "Switch")) {
        roms += entry.path().filename().string().rfind("Chronicle I-III", 0) == 0 ? 1 : 0;
    }
    require(chronicles == 3 && roms == 1,
            "three games, one ROM: " + std::to_string(chronicles) + ", " + std::to_string(roms));
}

void test_missing_parts(const Fixture& f) {
    // As a download leaves it: full size, with a hole where data has yet to arrive.
    const auto folder = f.inbox / "partial";
    write(folder / "Partial.gba", std::string(100000, 'p'));
    pack(folder / "Partial.7z", {folder / "Partial.gba"});
    auto request = f.suggest(folder / "Partial.7z");
    fs::resize_file(folder / "Partial.7z", 1 << 20);
    f.require_problem(request, "may still be downloading");
    fs::resize_file(folder / "Partial.7z", 0);
    fs::resize_file(folder / "Partial.7z", 1 << 20);
    const auto found = recognise_games({folder / "Partial.7z"}, f.options);
    require(found.notes.size() == 1 && found.notes[0].find("still be downloading") != std::string::npos,
            "an unreadable partial archive says so");
}

void test_machine_names_and_nsz(const Fixture& f) {
    const auto folder = f.inbox / "Creature_Tales_Z-B_NSW-GROUP";
    write(folder / "v-creature_tales_z_b.nsz", nsp("0100eeeeffff0000"));
    const auto request = f.suggest(folder / "v-creature_tales_z_b.nsz");
    require(request.display_name == "Creature Tales Z-B", "name from the folder: " + request.display_name);
    f.require_problem(request, "nsz program");
    // Stands in for nsz: "nsz -D file -o folder".
    const auto tool = fs::path(std::getenv("HOME")) / ".local/bin/nsz";
    write(tool, "#!/bin/sh\nb=$(basename \"$2\" .nsz)\ncp \"$2\" \"$4/$b.nsp\"\n");
    fs::permissions(tool, fs::perms::owner_all);
    f.require_registered(request, f.games / "Switch" / "Creature Tales Z-B.nsp");
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-game-import-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        const auto home = root / "home";
        fs::create_directories(home);
        ::setenv("HOME", home.c_str(), 1);
        require(GameMetaStore::default_path().string().rfind(home.string(), 0) == 0,
                "the metadata store is in the throwaway home");
        // The scan only checks that an emulator is there.
        for (const char* core : {"mgba", "pcsx_rearmed"}) {
            write(home / ".config/retroarch/cores" / (std::string(core) + "_libretro.so"), "");
        }
        const auto emulator = home / "Ryujinx";
        write(emulator, "#!/bin/sh\nexit 0\n");
        fs::permissions(emulator, fs::perms::owner_all);
        ::setenv("ARCHSTREAMER_RYUJINX", emulator.c_str(), 1);
        ::setenv("ARCHSTREAMER_YUZU", emulator.c_str(), 1);

        ::setenv("PATH", "/usr/bin:/bin", 1); // Not the user's own nsz.
        Fixture fixture{root};
        fs::create_directories(fixture.games);
        test_suggestions(fixture);
        test_copy(fixture);
        test_bad_input(fixture);
        test_several_and_move(fixture);
        test_cancel(fixture);
        test_in_library(fixture);
        test_entry_whose_file_is_gone(fixture);
        test_multi_file(fixture);
        test_switch(fixture);
        test_names();
        test_headers(fixture);
        if (find_7z()) {
            test_archives(fixture);
            test_folder(fixture);
            test_cartridge_of_several_games(fixture);
            test_missing_parts(fixture);
        } else {
            std::cout << "7z is not installed: archive tests skipped\n";
        }
        test_machine_names_and_nsz(fixture);
        std::cout << "game import tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
