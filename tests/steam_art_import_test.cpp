// Matching Steam shortcuts to catalog games when importing their artwork.
// Links only archstreamer_core.
#include "common/steam_art_import.hpp"

#include <chrono>
#include <cstdint>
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

std::string shortcut(char id, const std::string& name, const std::string& rom) {
    const std::string nul(1, '\0');
    return nul + std::string(1, id) + nul + "\x02" "appid" + nul + std::string{id, 0, 0, 0}
        + "\x01" "appname" + nul + name + nul
        + "\x01" "exe" + nul + "\"/usr/bin/retroarch\" \"" + rom + "\"" + nul + "\x08";
}

} // namespace

int main() {
    const auto root = fs::temp_directory_path() /
        ("archstreamer-steam-art-test-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    int result = 0;
    try {
        const auto config = root / "config";
        const auto games = root / "Games";
        const std::string nul(1, '\0');
        write(config / "shortcuts.vdf",
              nul + "shortcuts" + nul
                  + shortcut('1', "Tale: The Wild", "/elsewhere/tale.xci")
                  + shortcut('2', "Another Name", (games / "Blade (1.3).xci").string())
                  + shortcut('3', "Twin", "/elsewhere/twin.gba") + "\x08\x08");
        for (const char* id : {"49", "50", "51"}) { // '1', '2', '3'
            write(config / "grid" / (std::string(id) + "p.png"), id);
        }

        const std::vector<GameArtImportTarget> targets{
            // Both names come down to the same letters.
            {"tale", "Tale - The Wild", "tale-the-wild", games / "Tale (1.8).m3m", games / "other.xci"},
            // Steam knows the ROM, the catalog lists the .m3m.
            {"blade", "Blade", "blade", games / "Blade (1.3).m3m", games / "Blade (1.3).xci"},
            {"twin-gb", "Twin", "twin", games / "a.gb", {}},
            {"twin-gba", "Twin", "twin", games / "a.gba", {}},
        };
        SteamArtImportOptions options;
        options.steam_config_dir = config;
        const auto art = root / "Art";
        const auto imported = import_steam_grid_art(targets, art, options);
        require(fs::exists(art / "tale" / "boxart.png"), "a game does not clash with its own name");
        require(fs::exists(art / "blade" / "boxart.png"), "an .m3m game matches by its ROM");
        require(imported.matched_games == 2 && imported.unmatched_shortcuts.size() == 1,
                "two games with one name stay unmatched");

        // Longer than the block the comparison reads at a time.
        options.replace_when_different = true;
        const auto source = config / "grid" / "49p.png";
        const auto copy = art / "tale" / "boxart.png";
        const std::string image(200'000, 'a');
        write(source, image);
        write(copy, image);
        const auto same = import_steam_grid_art(targets, art, options);
        require(same.files_replaced == 0 && same.files_skipped == 2, "an unchanged image is left alone");
        write(copy, image.substr(1) + "b");
        const auto changed = import_steam_grid_art(targets, art, options);
        require(changed.files_replaced == 1 && changed.files_skipped == 1,
                "an image of the same size that differs in its last byte is replaced");
        std::ifstream replaced(copy, std::ios::binary);
        require(std::string(std::istreambuf_iterator<char>(replaced), {}) == image,
                "the replaced image is the one from Steam");
        std::cout << "steam art import tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        result = 1;
    }
    std::error_code ec;
    fs::remove_all(root, ec);
    return result;
}
