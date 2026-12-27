#include "host/catalog/disc_convert.hpp"

#include "common/backup_paths.hpp"
#include "common/game_identity.hpp"
#include "file_undo.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_recognition.hpp"
#include "host/emulators/archive_tool.hpp"
#include "host/emulators/libretro_core_registry.hpp"
#include "import_util.hpp"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

namespace archstreamer {
namespace fs = std::filesystem;
using namespace import_util;
namespace {

// The most a CD holds, and then some.
constexpr std::uintmax_t kLargestCd = 900'000'000;

DiscConvertOptions with_defaults(DiscConvertOptions options) {
    // As the scan spells paths.
    options.rom_root = options.rom_root.lexically_normal();
    if (options.meta_root.empty()) {
        options.meta_root = default_metadata_root_for(options.rom_root);
    }
    if (options.backup_root.empty()) {
        options.backup_root = default_backup_root_for(options.rom_root);
    }
    return options;
}

GameCatalog scan(const DiscConvertOptions& options) {
    return scan_game_catalog(
        options.rom_root, LibretroCoreRegistry::ubuntu_defaults(), options.meta_root, nullptr);
}

fs::path chd_for(fs::path disc) {
    return disc.replace_extension(".chd");
}

fs::path backup_for(const fs::path& original, const DiscConvertOptions& options) {
    return options.backup_root / original.lexically_relative(options.rom_root);
}

/** Whether an image holds whole raw CD sectors, sync bytes and all. */
bool has_raw_sectors(const fs::path& image) {
    char head[12] = {};
    std::ifstream(image, std::ios::binary).read(head, sizeof(head));
    return std::string_view(head, sizeof(head))
        == std::string_view("\x00\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00", 12);
}

/** Fill in what an .iso is, or why it cannot be converted. */
void look_at_iso(ConvertibleGame& game) {
    const auto bytes = size_of(game.catalog_path);
    if (has_raw_sectors(game.catalog_path)) {
        game.kind = DiscKind::Cd;
        // chdman goes by the size alone.
        if (bytes % 2352 != 0 || bytes % 2048 == 0) {
            game.problem = "Its raw CD sectors cannot be read reliably without a .cue.";
        }
    } else if (bytes == 0 || bytes % 2048 != 0) {
        game.problem = "It is not a whole disc image; it may be cut short.";
    } else if (game.system_key == "psp" || bytes > kLargestCd) {
        game.kind = DiscKind::Dvd;
    }
}

/** The playlist with every .cue it lists changed to .chd; the rest stays as it is. */
std::string playlist_with_chds(const fs::path& playlist) {
    std::ifstream in(playlist, std::ios::binary);
    std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    std::string out;
    for (std::size_t at = 0; at < text.size();) {
        const auto end = std::min(text.find('\n', at), text.size() - 1) + 1;
        auto line = text.substr(at, end - at);
        at = end;
        const auto name = trimmed(line);
        if (!name.empty() && name.front() != '#' && normalized_extension(name) == "cue") {
            line.replace(line.find_last_not_of(" \t\r\n") - 3, 4, ".chd");
        }
        out += line;
    }
    return out;
}

/** What converting this game involves; nothing when there is nothing to convert. */
std::optional<ConvertibleGame> look_at(const HostedGame& hosted, const DiscConvertOptions& options) {
    ConvertibleGame game;
    game.game_id = hosted.info.id;
    game.display_name = catalog_label_for(hosted.info.display_name, hosted.info.version);
    game.system_key = hosted.info.system_key;
    game.system_name = hosted.info.system_name;
    game.catalog_path = hosted.content_path;
    const auto& path = game.catalog_path;
    const auto extension = normalized_extension(path);
    try {
        if (extension == "iso" && (game.system_key == "ps2" || game.system_key == "psp")) {
            game.discs = game.originals = {path};
            look_at_iso(game);
        } else if (extension == "cue" && game.system_key == "ps1") {
            game.kind = DiscKind::Cd;
            game.discs = game.originals = {path};
            for (const auto& track : companions_of(path).files) {
                game.originals.push_back(path.parent_path() / track);
            }
        } else if (extension == "m3u" && game.system_key == "ps1") {
            game.kind = DiscKind::Cd;
            game.originals = {path};
            for (const auto& listed : companions_of(path).files) {
                const auto file = path.parent_path() / listed;
                if (normalized_extension(file) != "cue") {
                    continue;
                }
                game.discs.push_back(file);
                game.originals.push_back(file);
                for (const auto& track : companions_of(file).files) {
                    const auto full = (file.parent_path() / track).lexically_normal();
                    if (std::find(game.originals.begin(), game.originals.end(), full)
                        == game.originals.end()) {
                        game.originals.push_back(full);
                    }
                }
            }
            if (game.discs.empty()) {
                return std::nullopt;
            }
        } else {
            return std::nullopt;
        }
    } catch (const std::exception& error) {
        game.problem = error.what();
        return game;
    }

    const auto problem = [&game](const std::string& text) {
        if (game.problem.empty()) {
            game.problem = text;
        }
    };
    for (const auto& file : game.originals) {
        game.bytes += size_of(file);
        std::error_code ec;
        if (fs::is_symlink(file, ec)) {
            problem(file_name(file) + " is a link to a file elsewhere.");
        }
        const auto backup = backup_for(file, options);
        if (path_exists(backup)) {
            problem("There is already a backup at " + backup.string() + ".");
        }
    }
    for (const auto& disc : game.discs) {
        const auto chd = chd_for(disc);
        if (path_exists(chd)) {
            problem("There is already a file at " + chd.string() + ".");
        }
        if (infer_system_key_from_path(chd) != game.system_key) {
            problem("It is not in a folder that the catalog reads as " + game.system_name + ".");
        }
    }
    return game;
}

std::vector<ConvertibleGame> look_at_all(
    const GameCatalog& catalog,
    const DiscConvertOptions& options) {
    std::vector<ConvertibleGame> games;
    std::map<fs::path, std::size_t> users;
    for (const auto& info : catalog.list().games) {
        const auto hosted = catalog.find_hosted(info.id);
        if (!hosted) {
            continue;
        }
        if (auto game = look_at(hosted->get(), options)) {
            for (const auto& file : game->originals) {
                ++users[file.lexically_normal()];
            }
            games.push_back(std::move(*game));
        }
    }
    for (auto& game : games) {
        for (const auto& file : game.originals) {
            if (game.problem.empty() && users[file.lexically_normal()] > 1) {
                game.problem = "Another game uses " + file_name(file) + " too.";
            }
        }
    }
    return games;
}

/** Reads chdman's output: how far it is, and what went wrong. */
class ChdmanOutput {
public:
    /** 0 to 1. */
    double done = 0;

    void add(std::string_view text) {
        for (const char ch : text) {
            if (ch == '\r' || ch == '\n') {
                finish_line();
            } else {
                line_ += ch;
            }
        }
    }

    std::string error() {
        finish_line();
        return last_;
    }

private:
    void finish_line() {
        // "Compressing, 12.3% complete... (ratio=45.6%)"
        if (const auto end = line_.find("% complete"); end != std::string::npos) {
            const auto start = line_.rfind(' ', end);
            done = std::clamp(
                std::strtod(line_.c_str() + (start == std::string::npos ? 0 : start), nullptr) / 100.0,
                0.0, 1.0);
        } else if (!trimmed(line_).empty()) {
            last_ = trimmed(line_);
        }
        line_.clear();
    }

    std::string line_;
    std::string last_;
};

void run_chdman(
    const std::vector<std::string>& argv,
    const std::string& failure,
    const std::function<bool(double)>& progress) {
    ChdmanOutput output;
    bool stopped = false;
    const int code = run_program(
        argv,
        [&] {
            stopped = !progress(output.done);
            return !stopped;
        },
        [&](std::string_view text) { output.add(text); });
    if (stopped) {
        throw Cancelled{};
    }
    if (code != 0) {
        const auto reason = output.error();
        throw std::runtime_error(failure + (reason.empty() ? "." : ": " + reason));
    }
}

void require_space(const fs::path& folder, std::uintmax_t bytes, const std::string& what) {
    auto existing = folder;
    while (!path_exists(existing) && existing.has_relative_path()) {
        existing = existing.parent_path();
    }
    std::error_code ec;
    const auto space = fs::space(existing, ec);
    if (!ec && space.available < bytes) {
        throw std::runtime_error("There is not enough room on the disk for " + what + ".");
    }
}

/**
 * Move an original out of the library. From another disk that is a copy, with the
 * original left under a name the scan ignores and added to @leftovers.
 */
void back_up(
    const fs::path& from,
    const fs::path& to,
    Undo& undo,
    std::vector<fs::path>& leftovers,
    const std::function<void()>& check_stop) {
    make_folders(to.parent_path(), undo);
    if (path_exists(to)) {
        throw std::runtime_error("There is already a backup at " + to.string());
    }
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) {
        undo.add([from, to] {
            std::error_code undo_ec;
            fs::rename(to, from, undo_ec);
        });
        return;
    }
    if (ec != std::errc::cross_device_link) {
        throw std::runtime_error("Could not move " + file_name(from) + ": " + ec.message());
    }
    require_space(to.parent_path(), size_of(from), "the backup");
    copy_in(from, to, undo, [&](std::uintmax_t) { check_stop(); });
    auto aside = from;
    aside += kPartSuffix;
    rename_file(from, aside, undo);
    leftovers.push_back(aside);
}

std::set<std::string> ids_in(const GameCatalog& catalog) {
    std::set<std::string> ids;
    for (const auto& game : catalog.list().games) {
        ids.insert(game.id);
    }
    return ids;
}

} // namespace

ConvertibleGames find_convertible_games(const DiscConvertOptions& given) {
    const auto options = with_defaults(given);
    ConvertibleGames found;
    if (!find_program({"chdman"})) {
        found.problem = "Converting needs the chdman program, which is not installed. "
                        "It comes with MAME's tools (mame-tools on Ubuntu).";
    } else {
        found.problem = backup_root_problem(options.backup_root, options.rom_root);
    }
    found.games = look_at_all(scan(options), options);
    if (found.problem.empty()) {
        found.backup_bytes = bytes_in(options.backup_root);
    }
    return found;
}

DiscConvertReport convert_games(
    const std::vector<ConvertibleGame>& games,
    const DiscConvertOptions& given,
    const std::function<bool(const DiscConvertProgress&)>& progress) {
    const auto options = with_defaults(given);
    DiscConvertReport report;
    double bytes_total = 0;
    for (const auto& game : games) {
        DiscConvertOutcome outcome;
        outcome.display_name = game.display_name;
        outcome.bytes_before = game.bytes;
        report.games.push_back(std::move(outcome));
        bytes_total += static_cast<double>(game.bytes);
    }
    const auto chdman = find_program({"chdman"});
    const auto refusal = !chdman ? std::string("The chdman program is not installed.")
                                 : backup_root_problem(options.backup_root, options.rom_root);
    if (!refusal.empty()) {
        for (auto& game : report.games) {
            game.message = refusal;
        }
        return report;
    }

    DiscConvertProgress state;
    double bytes_done = 0;
    for (std::size_t i = 0; i < games.size(); ++i) {
        auto& outcome = report.games[i];
        if (report.cancelled) {
            outcome.message = "Stopped.";
            continue;
        }
        state.current = outcome.display_name;
        const auto show = [&](const std::string& step, double part) {
            state.step = step;
            state.done = bytes_total > 0
                ? (bytes_done + part * static_cast<double>(games[i].bytes)) / bytes_total
                : 0;
            return !progress || progress(state);
        };

        bool moved = false;
        ConvertibleGame game;
        try {
            if (!show("Checking the library", 0)) {
                throw Cancelled{};
            }
            // Look again: files may have changed since the user was shown them.
            const auto before = scan(options);
            const auto now = look_at_all(before, options);
            const auto found = std::find_if(now.begin(), now.end(), [&](const auto& candidate) {
                return candidate.game_id == games[i].game_id
                    && candidate.catalog_path == games[i].catalog_path;
            });
            if (found == now.end()) {
                throw std::runtime_error("The catalog no longer lists it as it was.");
            }
            game = *found;
            if (game.kind == DiscKind::Unknown) {
                game.kind = games[i].kind;
            }
            if (!game.problem.empty()) {
                throw std::runtime_error(game.problem);
            }
            if (game.kind == DiscKind::Unknown) {
                throw std::runtime_error("Choose whether it came on a CD or a DVD.");
            }
            outcome.bytes_before = game.bytes;
            require_space(game.catalog_path.parent_path(), game.bytes, "the converted game");

            Undo undo;
            std::vector<fs::path> parts;
            const auto count = game.discs.size();
            for (std::size_t disc = 0; disc < count; ++disc) {
                const auto& source = game.discs[disc];
                auto part = chd_for(source);
                part += kPartSuffix;
                undo.add([part] {
                    std::error_code ec;
                    fs::remove(part, ec);
                });
                parts.push_back(part);

                const auto which = count == 1
                    ? std::string("the disc")
                    : "disc " + std::to_string(disc + 1) + " of " + std::to_string(count);
                // Converting is most of the work, verifying the rest.
                const auto step = [&](const std::string& verb, double from, double share) {
                    return [&, verb, from, share](double done) {
                        return show(
                            verb + " " + which,
                            (static_cast<double>(disc) + from + share * done)
                                / static_cast<double>(count));
                    };
                };
                std::vector<std::string> argv{
                    chdman->string(), game.kind == DiscKind::Cd ? "createcd" : "createdvd", "-f",
                    "-i", source.string(), "-o", part.string()};
                if (game.system_key == "psp") {
                    // PSP games read single sectors, which larger blocks make slow.
                    argv.insert(argv.end(), {"-hs", "2048"});
                }
                run_chdman(argv, "chdman could not convert " + file_name(source),
                           step("Converting", 0.0, 0.8));
                run_chdman({chdman->string(), "verify", "-i", part.string()},
                           "The converted file is damaged", step("Verifying", 0.8, 0.2));
                outcome.bytes_after += size_of(part);
            }
            if (outcome.bytes_after >= game.bytes) {
                throw std::runtime_error("It would not get any smaller, so it was left as it is.");
            }

            const auto swap_step = [&] {
                if (!show("Swapping the files", 1)) {
                    throw Cancelled{};
                }
            };
            swap_step();
            moved = true;
            const auto playlist = normalized_extension(game.catalog_path) == "m3u"
                ? playlist_with_chds(game.catalog_path)
                : std::string{};
            std::vector<fs::path> leftovers;
            for (const auto& original : game.originals) {
                back_up(original, backup_for(original, options), undo, leftovers, swap_step);
            }
            for (std::size_t disc = 0; disc < count; ++disc) {
                rename_file(parts[disc], chd_for(game.discs[disc]), undo);
            }
            if (!playlist.empty()) {
                write_text(game.catalog_path, playlist, undo);
            }

            (void)show("Checking the catalog", 1);
            const auto after = scan(options);
            const auto at = playlist.empty() ? chd_for(game.catalog_path) : game.catalog_path;
            const auto hosted = after.find_hosted(game.game_id);
            if (!hosted || hosted->get().content_path != at) {
                throw std::runtime_error("The catalog did not pick up the converted game.");
            }
            const auto ids = ids_in(after);
            for (const auto& id : ids_in(before)) {
                if (!ids.contains(id)) {
                    const auto lost = before.find(id);
                    throw std::runtime_error(
                        "The converted file would hide another game from the catalog: "
                        + (lost ? lost->display_name : id));
                }
            }
            undo.commit();
            outcome.ok = true;
            for (const auto& path : leftovers) {
                std::error_code ec;
                fs::remove(path, ec); // Its copy is in the backups folder.
            }
        } catch (const Cancelled&) {
            report.cancelled = true;
            outcome.message = "Stopped.";
        } catch (const std::exception& error) {
            outcome.message = error.what();
        }
        if (!outcome.ok && moved) {
            for (const auto& original : game.originals) {
                if (!is_file(original)) {
                    outcome.message += "\n" + file_name(original) + " could not be put back. It is at " +
                        backup_for(original, options).string() + ".";
                }
            }
            try {
                (void)scan(options); // Points the database at the originals again.
            } catch (const std::exception&) {
                // The next scan will do it.
            }
        }
        bytes_done += static_cast<double>(games[i].bytes);
    }
    return report;
}

} // namespace archstreamer
