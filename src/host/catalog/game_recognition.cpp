#include "host/catalog/game_recognition.hpp"

#include "common/game_identity.hpp"
#include "common/m3m_playlist.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/emulators/archive_tool.hpp"
#include "host/emulators/switch/switch_title_id.hpp"
#include "import_util.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <unordered_map>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#include <unistd.h>
#endif

namespace archstreamer {
namespace fs = std::filesystem;
using namespace import_util;
namespace {

constexpr std::size_t kHeadBytes = 64 * 1024;

// ---- Names ----

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> parts;
    std::istringstream in(text);
    std::string part;
    while (std::getline(in, part, separator)) {
        parts.push_back(trimmed(part));
    }
    return parts;
}

/** "USA, Europe" -> "usa-europe" when every word is a region; else empty. */
std::string region_from_tag(const std::string& tag) {
    static const std::set<std::string> kRegions{
        "usa", "europe", "japan", "world", "australia", "france", "germany", "spain",
        "italy", "korea", "china", "taiwan", "brazil", "asia", "uk", "canada",
        "netherlands", "sweden",
    };
    // GoodTools short forms.
    static const std::map<std::string, std::string> kShort{{"U", "usa"}, {"E", "europe"}, {"J", "japan"}};
    if (const auto found = kShort.find(tag); found != kShort.end()) {
        return found->second;
    }
    const auto words = split(lower_string(tag), ',');
    const bool all = !words.empty() && std::all_of(words.begin(), words.end(), [](const auto& word) {
        return kRegions.contains(word);
    });
    return all ? canonical_token(tag) : std::string{};
}

/** "En,Ja,Zh-Hant" -> "en"; the first one when English is not there; else empty. */
std::string language_from_tag(const std::string& tag) {
    static const std::regex kLanguage("[A-Z][a-z](-[A-Za-z]+)?");
    const auto words = split(tag, ',');
    if (words.empty() || !std::all_of(words.begin(), words.end(), [](const auto& word) {
            return std::regex_match(word, kLanguage);
        })) {
        return {};
    }
    const bool english = std::any_of(words.begin(), words.end(), [](const auto& word) {
        return word.substr(0, 2) == "En";
    });
    return english ? "en" : lower_string(words.front());
}

/** "1.3.2", "v1.3.2", "Rev 2", "Special Edition" -> version text; else empty. */
std::string version_from_tag(const std::string& tag) {
    static const std::regex kDotted("[vV]?([0-9]+(\\.[0-9]+)+(_[0-9]+)?)");
    static const std::regex kWords("rev [0-9a-z.]+|.+ edition", std::regex::icase);
    std::smatch match;
    if (std::regex_match(tag, match, kDotted)) {
        return match[1];
    }
    return std::regex_match(tag, kWords) ? tag : std::string{};
}

/** Letters and digits only, so "Z-A" and "z_a" compare equal. */
std::string bare(std::string_view text) {
    std::string out;
    for (const char ch : lower_string(fold_common_latin_accents(std::string(text)))) {
        const auto byte = static_cast<unsigned char>(ch);
        if (std::isalnum(byte) || byte >= 0x80) {
            out.push_back(ch);
        }
    }
    return out;
}

/** The numbers in a title, roman ones included: what tells sequels apart. */
std::multiset<std::string> numbers_in(std::string_view title) {
    static const std::regex kNumber("[0-9]+|[ivx]+");
    static const std::map<std::string, std::string> kRoman{
        {"i", "1"}, {"ii", "2"}, {"iii", "3"}, {"iv", "4"}, {"v", "5"}, {"vi", "6"}, {"vii", "7"},
        {"viii", "8"}, {"ix", "9"}, {"x", "10"}, {"xi", "11"}, {"xii", "12"}, {"xiii", "13"},
    };
    std::multiset<std::string> numbers;
    for (const auto& word : split(canonical_token(std::string(title)), '-')) {
        if (std::regex_match(word, kNumber)) {
            const auto roman = kRoman.find(word);
            numbers.insert(roman != kRoman.end() ? roman->second : word);
        }
    }
    return numbers;
}

/** "v-some_game" and the like: written for a machine, not to be read. */
bool looks_machine_named(const std::string& title) {
    return title.find('_') != std::string::npos
        || (title.find(' ') == std::string::npos && title.find('.') != std::string::npos);
}

/** "Some_Game_NSW-GROUP" -> "Some Game". */
std::string readable_title(std::string title) {
    static const std::regex kReleaseTail(
        "\\s+(NSW|NSP|XCI|PS1|PSX|PS2|PSP|NGC|GCN|WII|GBA|NDS|3DS|N64|SNES)\\b.*$", std::regex::icase);
    if (looks_machine_named(title)) {
        std::replace(title.begin(), title.end(), '_', ' ');
        if (title.find(' ') == std::string::npos) {
            std::replace(title.begin(), title.end(), '.', ' ');
        }
        title = std::regex_replace(title, kReleaseTail, "");
    }
    return trimmed(title);
}

// ---- Headers ----

std::uint64_t number_at(std::string_view bytes, std::size_t offset, int size, bool big_endian = false) {
    std::uint64_t value = 0;
    for (int i = 0; i < size; ++i) {
        const auto at = offset + static_cast<std::size_t>(big_endian ? i : size - 1 - i);
        value = value << 8 | static_cast<unsigned char>(bytes[at]);
    }
    return value;
}

struct NspEntry {
    std::string name;
    std::uint64_t offset = 0;
    std::uint64_t bytes = 0;
};

std::vector<NspEntry> read_nsp_entries(std::string_view head) {
    std::vector<NspEntry> entries;
    if (head.size() < 16 || head.substr(0, 4) != "PFS0") {
        return entries;
    }
    const auto count = number_at(head, 4, 4);
    const auto names = 16 + count * 24;
    const auto data = names + number_at(head, 8, 4);
    if (count > 512 || data > head.size()) {
        return entries;
    }
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto at = 16 + i * 24;
        const auto name = names + number_at(head, at + 16, 4);
        if (name < data) {
            const auto end = std::min<std::uint64_t>(head.find('\0', name), data);
            entries.push_back({std::string(head.substr(name, end - name)),
                               data + number_at(head, at, 8), number_at(head, at + 8, 8)});
        }
    }
    return entries;
}

std::string first_match(const std::string& text, const std::regex& pattern) {
    std::smatch match;
    return std::regex_search(text, match, pattern) ? match[1].str() : std::string{};
}

/** The id in an unencrypted .cnmt.xml, for a dump without a ticket. */
std::string title_id_from_nsp_xml(const fs::path& file, std::string_view head) {
    static const std::regex kId("<Id>\\s*0x(0100[0-9a-fA-F]{12})\\s*</Id>");
    for (const auto& entry : read_nsp_entries(head)) {
        if (entry.name.ends_with(".cnmt.xml") && entry.bytes < 1024 * 1024) {
            std::ifstream in(file, std::ios::binary);
            in.seekg(static_cast<std::streamoff>(entry.offset));
            std::string xml(entry.bytes, '\0');
            in.read(xml.data(), static_cast<std::streamsize>(xml.size()));
            return upper(first_match(xml, kId));
        }
    }
    return {};
}

std::string read_head(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string head(kHeadBytes, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
    return head;
}

/** A hole in the file, as downloads leave where data has yet to arrive. */
bool has_missing_parts(const fs::path& file) {
#if defined(_WIN32)
    (void)file;
    return false;
#else
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    const auto end = ::lseek(fd, 0, SEEK_END);
    const auto hole = ::lseek(fd, 0, SEEK_HOLE);
    ::close(fd);
    return hole >= 0 && hole < end;
#endif
}

std::string extension_of(const fs::path& name) {
    return normalized_extension(name);
}

// ---- Companions ----

/** Files a playlist or cue sheet lists, given its text. */
std::vector<fs::path> listed_files(const fs::path& name, const std::string& text) {
    const bool playlist = extension_of(name) == "m3u";
    std::vector<fs::path> found;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        line = trimmed(line);
        if (playlist) {
            if (!line.empty() && line.front() != '#') {
                found.emplace_back(line);
            }
            continue;
        }
        if (upper(line.substr(0, 5)) != "FILE ") {
            continue;
        }
        // FILE "name" BINARY, or FILE name BINARY.
        const auto rest = trimmed(line.substr(5));
        const bool quotes = !rest.empty() && rest.front() == '"';
        const auto end = quotes ? rest.find('"', 1) : rest.rfind(' ');
        if (end == std::string::npos) {
            throw std::runtime_error("Cannot read this line of the cue sheet: " + line);
        }
        found.emplace_back(quotes ? rest.substr(1, end - 1) : trimmed(rest.substr(0, end)));
    }
    if (found.empty()) {
        throw std::runtime_error(file_name(name) + " does not list any files.");
    }
    return found;
}

/** Where a playlist's files are: a folder on disk, or an archive. */
struct FileSource {
    std::function<bool(const fs::path&)> has;
    std::function<std::string(const fs::path&)> text;
};

GameCompanions collect_companions(const fs::path& name, const FileSource& source) {
    GameCompanions out;
    const auto extension = extension_of(name);
    if (extension != "m3u" && extension != "cue") {
        return out;
    }
    const auto add = [&out](const fs::path& path) {
        if (std::find(out.files.begin(), out.files.end(), path) == out.files.end()) {
            out.files.push_back(path);
        }
    };
    for (const auto& item : listed_files(name, source.text(name.filename()))) {
        const auto relative = item.lexically_normal();
        if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") {
            throw std::runtime_error(
                file_name(name) + " points outside its own folder: " + item.string());
        }
        if (!source.has(relative)) {
            throw std::runtime_error(
                file_name(name) + " needs a file that is missing: " + item.string());
        }
        add(relative);
        if (extension != "m3u") {
            continue;
        }
        out.hides.push_back(lower_name(relative));
        if (extension_of(relative) == "cue") {
            const auto folder = relative.parent_path();
            const FileSource nested{
                [&](const fs::path& path) { return source.has(folder / path); },
                [&](const fs::path& path) { return source.text(folder / path); },
            };
            for (const auto& track : collect_companions(relative.filename(), nested).files) {
                add((folder / track).lexically_normal());
            }
        }
    }
    return out;
}

// ---- Files ----

/** One game, update or DLC file, on disk or in an archive. */
struct Item {
    enum class Kind { Game, Update, Dlc };
    fs::path source;
    std::string member;
    /** Its own name, wherever it is. */
    fs::path name;
    std::uintmax_t bytes = 0;
    std::vector<GameImportMember> companions;
    GameNameParts parts;
    GameFileFacts facts;
    Kind kind = Kind::Game;
    std::string problem;
};

struct FileResult {
    std::vector<Item> items;
    /** Names this file accounts for, so they are not games of their own. */
    std::vector<fs::path> covers;
    std::vector<std::string> notes;
};

bool is_switch_package(const std::string& extension) {
    return extension == "nsp" || extension == "nsz" || extension == "xci" || extension == "xcz";
}

void classify(Item& item, const std::string& head) {
    const auto extension = extension_of(item.name);
    item.parts = read_game_name(item.name.stem().string());
    item.facts = read_game_header(head, extension);
    if (item.facts.title_id.empty() && item.member.empty() && extension == "nsp") {
        item.facts.title_id = title_id_from_nsp_xml(item.source, head);
    }
    if (item.facts.title_id.empty()) {
        item.facts.title_id = item.parts.title_id;
    }
    if (!is_switch_package(extension)) {
        return;
    }
    if (const auto& id = item.facts.title_id; !id.empty()) {
        const auto low = std::stoull(id, nullptr, 16) & 0x1FFF;
        item.kind = low == 0 ? Item::Kind::Game : low == 0x800 ? Item::Kind::Update : Item::Kind::Dlc;
    } else {
        item.kind = item.parts.update ? Item::Kind::Update
            : item.parts.dlc          ? Item::Kind::Dlc
                                      : Item::Kind::Game;
    }
}

bool worth_reading(const std::string& extension) {
    return is_switch_package(extension) || extension == "iso" || extension == "chd" || extension == "rvz";
}

FileResult look_at_archive(const fs::path& archive) {
    FileResult result;
    const auto entries = list_archive(archive);
    std::map<std::string, std::uintmax_t> sizes;
    for (const auto& entry : entries) {
        const auto path = fs::path(entry.path);
        // Never follow a name out of the folder we unpack into.
        if (!path.is_absolute() && !path.empty() && *path.lexically_normal().begin() != "..") {
            sizes.emplace(entry.path, entry.bytes);
        }
    }
    const auto has_extension = [&](std::string_view extension) {
        return std::any_of(sizes.begin(), sizes.end(), [&](const auto& entry) {
            return extension_of(entry.first) == extension;
        });
    };
    if (extension_of(archive) == "zip" && has_extension("nds")) {
        // The DS emulator reads these as they are.
        Item item{archive, {}, archive.filename(), size_of(archive), {}, {}, {}, Item::Kind::Game, {}};
        classify(item, {});
        result.items.push_back(std::move(item));
        return result;
    }

    std::vector<Item> items;
    std::set<std::string> covered;
    for (const auto& [path, bytes] : sizes) {
        const auto extension = extension_of(path);
        if (extension == "zip" || extension == "m3m" || import_systems_for(path).empty()) {
            continue;
        }
        Item item{archive, path, fs::path(path).filename(), bytes, {}, {}, {}, Item::Kind::Game, {}};
        if (extension == "cue" || extension == "m3u") {
            const auto folder = fs::path(path).parent_path();
            const auto inside = [folder](const fs::path& name) {
                return (folder / name).lexically_normal().generic_string();
            };
            const FileSource source{
                [&](const fs::path& name) { return sizes.contains(inside(name)); },
                [&](const fs::path& name) {
                    // A solid archive has to be unpacked up to this file.
                    return read_archive_file(archive, inside(name), kHeadBytes, std::chrono::minutes(2));
                },
            };
            try {
                for (const auto& name : collect_companions(path, source).files) {
                    const auto entry = inside(name);
                    covered.insert(entry);
                    item.companions.push_back({entry, name.generic_string(), sizes.at(entry)});
                }
            } catch (const std::exception& error) {
                item.problem = error.what();
            }
        }
        items.push_back(std::move(item));
    }
    for (auto& item : items) {
        if (covered.contains(item.member)) {
            continue;
        }
        const auto extension = extension_of(item.name);
        classify(item, worth_reading(extension)
                           ? read_archive_file(archive, item.member, kHeadBytes, std::chrono::seconds(20))
                           : std::string{});
        result.items.push_back(std::move(item));
    }
    if (entries.empty()) {
        result.notes.push_back(
            find_7z() ? file_name(archive) + (has_missing_parts(archive)
                      ? " is incomplete: parts of it are missing. It may still be downloading."
                      : " could not be opened. It may be damaged, incomplete or need a password.")
                      : file_name(archive) + " needs the 7z program, which is not installed.");
    }
    return result;
}

FileResult look_at_file(const fs::path& path) {
    if (is_archive_file(path)) {
        return look_at_archive(path);
    }
    FileResult result;
    const auto extension = extension_of(path);
    if (import_systems_for(path).empty()) {
        return result;
    }
    Item item{path, {}, path.filename(), size_of(path), {}, {}, {}, Item::Kind::Game, {}};
    try {
        for (const auto& name : companions_of(path).files) {
            result.covers.push_back((path.parent_path() / name).lexically_normal());
        }
    } catch (const std::exception&) {
        // Planning reports it on the card.
    }
    classify(item, worth_reading(extension) ? read_head(path) : std::string{});
    result.items.push_back(std::move(item));
    return result;
}

/** Look at every file, a few at a time: each archive means starting 7z. */
std::vector<FileResult> look_at_files(const std::vector<fs::path>& files, const std::atomic<bool>* stop) {
    std::vector<FileResult> results(files.size());
    std::atomic<std::size_t> next{0};
    const auto work = [&] {
        for (std::size_t i = next++; i < files.size() && !(stop != nullptr && *stop); i = next++) {
            try {
                results[i] = look_at_file(files[i]);
            } catch (const std::exception& error) {
                results[i].notes.push_back(file_name(files[i]) + ": " + error.what());
            }
        }
    };
    std::vector<std::thread> threads;
    const auto count = std::min<std::size_t>(
        files.size(), std::clamp(std::thread::hardware_concurrency(), 1u, 6u));
    for (std::size_t i = 1; i < count; ++i) {
        threads.emplace_back(work);
    }
    work();
    for (auto& thread : threads) {
        thread.join();
    }
    return results;
}

// ---- Putting it together ----

std::string base_title_id(const std::string& title_id) {
    if (!looks_like_switch_title_id(title_id)) {
        return {};
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llX", std::stoull(title_id, nullptr, 16) & ~0x1FFFull);
    return text;
}

bool newer_version(const std::string& a, const std::string& b) {
    const auto left = split(a, '.');
    const auto right = split(b, '.');
    return std::lexicographical_compare(
        right.begin(), right.end(), left.begin(), left.end(), [](const auto& x, const auto& y) {
            return std::strtoul(x.c_str(), nullptr, 10) < std::strtoul(y.c_str(), nullptr, 10);
        });
}

/** The most readable name among the file, its archive and its folder that means the same. */
std::string best_title(const Item& item) {
    auto best = item.parts.title;
    if (!looks_machine_named(best)) {
        return best;
    }
    for (const auto& other : {item.source.stem().string(), file_name(item.source.parent_path())}) {
        const auto title = readable_title(read_game_name(other).title);
        // Capitals tell a written name from a machine one once underscores are gone.
        const bool written = std::any_of(title.begin(), title.end(), [](unsigned char ch) {
            return std::isupper(ch);
        });
        if (written && title_similarity(title, best) >= 0.6) {
            return title;
        }
    }
    return readable_title(best);
}

GameImportRequest request_for(const Item& item, const GameImportOptions& options) {
    GameImportRequest request;
    request.source = item.source;
    request.member = item.member;
    request.member_bytes = item.member.empty() ? 0 : item.bytes;
    request.member_companions = item.companions;
    request.problem = item.problem;
    const auto systems = import_systems_for(item.name);
    if (systems.size() == 1) {
        request.system_key = systems.front().key;
    } else if (!item.facts.system_key.empty()) {
        request.system_key = item.facts.system_key;
    } else if (const auto inferred = infer_system_key_from_path(item.source.parent_path() / item.name)) {
        request.system_key = *inferred;
    }
    request.display_name = best_title(item);
    request.version = item.parts.version;
    if (!item.parts.language.empty()) {
        request.language = item.parts.language;
    }
    request.region = item.parts.region;
    request.title_id = item.facts.title_id;

    // A Meta JSON that is already there knows better.
    if (!item.member.empty()) {
        return request;
    }
    const auto inside = import_library_path(item.source, options.rom_root);
    auto meta = item.source;
    meta.replace_extension(".json");
    if (inside) {
        meta = resolve_existing_rom_meta(
            options.rom_root,
            options.meta_root.empty() ? default_metadata_root_for(options.rom_root) : options.meta_root,
            *inside);
    }
    if (!is_file(meta)) {
        return request;
    }
    GameInfo info;
    info.display_name = request.display_name;
    info.supports_multiplayer = request.supports_multiplayer;
    info.max_players = request.max_players;
    try {
        apply_game_metadata(info, meta);
    } catch (const std::exception&) {
        return request; // Not a game's, or broken: registering writes a good one.
    }
    request.display_name = info.display_name;
    if (!catalog_version_is_unspecified(info.version)) {
        request.version = info.version == "0" ? std::string{} : info.version;
    }
    request.language = info.language;
    if (info.region != "unknown") {
        request.region = info.region;
    }
    request.supports_singleplayer = info.supports_singleplayer;
    request.supports_multiplayer = info.supports_multiplayer;
    request.min_players = info.min_players;
    request.max_players = info.max_players;
    return request;
}

GameImportAddon addon_for(const Item& item) {
    GameImportAddon addon;
    addon.source = item.source;
    addon.member = item.member;
    addon.bytes = item.bytes;
    addon.title_id = upper(item.facts.title_id);
    addon.update = item.kind == Item::Kind::Update;
    addon.version = addon.update ? item.parts.version : std::string{};
    return addon;
}

/** The game an update or DLC is for, or -1. */
int game_for_addon(const Item& addon, const std::vector<Item>& games) {
    const auto base = base_title_id(addon.facts.title_id);
    int best = -1;
    double best_score = 0;
    int unknown = 0;
    for (std::size_t i = 0; i < games.size(); ++i) {
        const auto& game = games[i];
        if (!is_switch_package(extension_of(game.name))) {
            continue;
        }
        if (!game.facts.title_id.empty() && !base.empty()) {
            if (upper(game.facts.title_id) == base) {
                return static_cast<int>(i);
            }
            continue; // Both say what they are, and they differ.
        }
        ++unknown;
        const auto title = bare(best_title(game));
        const auto other = bare(addon.parts.title);
        // "Game - Some Pack" starts with, or holds, the game's own title. Longer wins,
        // so "Game 2 - Some Pack" goes to "Game 2".
        const double score = !title.empty() && other.find(title) != std::string::npos
            ? 1.0 + static_cast<double>(title.size())
            : title_similarity(title, other);
        if (score > best_score) {
            best = static_cast<int>(i);
            best_score = score;
        }
    }
    return best_score >= 0.6 || (unknown == 1 && best_score >= 0.3) ? best : -1;
}

/**
 * "Game - Island Transfer Tool" beside "Game": a program of its own, so its title id says
 * game, but it only moves saves between consoles.
 */
bool is_transfer_tool(const Item& item, const std::vector<Item>& games) {
    const auto title = lower_string(best_title(item));
    return is_switch_package(extension_of(item.name)) && title.ends_with(" transfer tool")
        && std::any_of(games.begin(), games.end(), [&](const Item& game) {
               return &game != &item && title.starts_with(lower_string(best_title(game)) + " - ");
           });
}

/** The start of a cartridge's secure partition, which lists what is on it. */
std::string read_secure_partition(const Item& item) {
    const auto read = [&item](std::uintmax_t skip, std::size_t bytes) {
        if (!item.member.empty()) {
            // It can be hundreds of megabytes in, all of which have to be unpacked.
            return read_archive_file(item.source, item.member, bytes, std::chrono::minutes(1), skip);
        }
        std::ifstream in(item.source, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(skip));
        std::string out(bytes, '\0');
        in.read(out.data(), static_cast<std::streamsize>(bytes));
        out.resize(static_cast<std::size_t>(std::max<std::streamsize>(in.gcount(), 0)));
        return out;
    };
    const auto head = read(0, 0x200);
    if (head.size() < 0x200 || head.compare(0x100, 4, "HEAD") != 0) {
        return {};
    }
    return read(number_at(head, 0x104, 4) * 0x200, kHeadBytes);
}

/** A cartridge of several games, told apart by the updates and DLC beside it. */
struct Cartridge {
    std::size_t game = 0;
    /** Per game on it, what belongs to that game. */
    std::vector<std::vector<const Item*>> addons;
};

/**
 * The cartridges of several games among @games. What is on one is encrypted, but its file
 * list says how many games there are, and each update says which game it is for.
 */
std::vector<Cartridge> find_cartridges(
    const std::vector<Item>& games, const std::vector<Item>& addons, std::vector<std::string>& notes) {
    std::vector<Cartridge> found;
    const auto unnamed_switch = [](const Item& game) {
        return is_switch_package(extension_of(game.name)) && game.facts.title_id.empty();
    };
    for (std::size_t i = 0; i < games.size(); ++i) {
        const auto extension = extension_of(games[i].name);
        const auto folder = games[i].source.parent_path();
        // With two such games in the folder there is no telling whose the updates are.
        if ((extension != "xci" && extension != "xcz")
            || std::count_if(games.begin(), games.end(), [&](const Item& other) {
                   return unnamed_switch(other) && other.source.parent_path() == folder;
               }) != 1
            || !unnamed_switch(games[i])) {
            continue;
        }
        Cartridge cartridge{i, {}};
        std::map<std::string, std::size_t> place;
        for (const auto& addon : addons) {
            const auto base = base_title_id(addon.facts.title_id);
            const bool named = std::any_of(games.begin(), games.end(), [&](const Item& game) {
                return !base.empty() && upper(game.facts.title_id) == base;
            });
            if (base.empty() || named || addon.source.parent_path() != folder) {
                continue;
            }
            const auto [at, added] = place.emplace(base, cartridge.addons.size());
            if (added) {
                cartridge.addons.emplace_back();
            }
            cartridge.addons[at->second].push_back(&addon);
        }
        if (cartridge.addons.size() < 2) {
            continue;
        }
        const auto count = games_on_cartridge(read_secure_partition(games[i]));
        if (count < 2 || cartridge.addons.size() > count) {
            continue;
        }
        if (cartridge.addons.size() < count) {
            notes.push_back(
                file_name(games[i].name) + " holds " + std::to_string(count) + " games, but only "
                + std::to_string(cartridge.addons.size())
                + " have an update or DLC beside it to tell them apart by. The others are left out.");
        }
        found.push_back(std::move(cartridge));
    }
    return found;
}

void attach_addons(
    GameImportRequest& request, std::vector<const Item*> addons, std::vector<std::string>& notes) {
    // Newest update first, so the ones after it are the ones to leave out.
    std::stable_sort(addons.begin(), addons.end(), [](const Item* a, const Item* b) {
        return newer_version(a->parts.version, b->parts.version);
    });
    std::set<std::string> ids;
    for (const auto* item : addons) {
        const auto addon = addon_for(*item);
        if (!addon.title_id.empty() && !ids.insert(addon.title_id).second) {
            notes.push_back("Left out " + file_name(item->name) + ": there is another, newer or equal, "
                            "for the same thing.");
            continue;
        }
        if (addon.update && !addon.version.empty()) {
            request.version = addon.version;
        }
        if (request.title_id.empty()) {
            request.title_id = base_title_id(addon.title_id);
        }
        request.addons.push_back(addon);
    }
    std::stable_sort(request.addons.begin(), request.addons.end(), [](const auto& a, const auto& b) {
        return std::pair(!a.update, a.title_id) < std::pair(!b.update, b.title_id);
    });
    request.switch_addons = !request.addons.empty();
}

} // namespace

GameNameParts read_game_name(std::string stem) {
    static const std::regex kAnyId("(?:^|[^0-9a-fA-F])(0100[0-9a-fA-F]{12})(?:[^0-9a-fA-F]|$)");
    static const std::regex kBuildNumber("v?[0-9]+", std::regex::icase);
    static const std::regex kNoise("nkit|eshop|nsp|xci|nsw2?u?|switch|trimmed", std::regex::icase);
    static const std::regex kUpdate("upd|update|patch", std::regex::icase);
    static const std::regex kDlc("dlc|dlc unlocker|add-?on content", std::regex::icase);
    static const std::regex kSiteTail(" - \\S*(dotcom|\\.(com|net|org|ws|to))$", std::regex::icase);
    static const std::regex kBareVersion("(.*\\S)\\s+[vV](0|[0-9]+(?:\\.[0-9]+)+)$");

    GameNameParts parts;
    parts.title_id = upper(first_match(stem, kAnyId));
    // Sites write ":" as "_".
    for (std::size_t at = 0; (at = stem.find("_ ", at)) != std::string::npos;) {
        stem.replace(at, 2, " - ");
    }
    if (lower_string(stem).ends_with(".nkit")) {
        stem.resize(stem.size() - 5);
    }

    // Take the tags at the end one by one; put back the ones we do not know.
    std::string kept;
    for (;;) {
        stem = trimmed(stem);
        const char close = stem.empty() ? '\0' : stem.back();
        const auto open = close == ')' ? stem.rfind('(') : close == ']' ? stem.rfind('[') : std::string::npos;
        if (open == std::string::npos || open == 0) {
            break;
        }
        const auto whole = stem.substr(open);
        const auto tag = trimmed(whole.substr(1, whole.size() - 2));
        stem.resize(open);
        if (const auto region = region_from_tag(tag); !region.empty()) {
            parts.region = region;
        } else if (const auto language = language_from_tag(tag); !language.empty()) {
            parts.language = language;
        } else if (const auto version = version_from_tag(tag); !version.empty()) {
            if (parts.version.empty()) {
                parts.version = version;
            }
        } else if (std::regex_match(tag, kUpdate)) {
            parts.update = true;
        } else if (std::regex_match(tag, kDlc)) {
            parts.dlc = true;
        } else if (close == ')' && !std::regex_match(tag, kBuildNumber) && !std::regex_match(tag, kNoise)) {
            // Something like "(Disc 1)": leave it for the user to judge.
            kept = " " + whole + kept;
        }
    }
    stem = std::regex_replace(stem, kSiteTail, "");
    std::smatch match;
    if (std::regex_match(stem, match, kBareVersion)) {
        if (parts.version.empty() && match[2] != "0") {
            parts.version = match[2];
        }
        stem = match[1];
    }
    parts.title = trimmed(stem) + kept;
    return parts;
}

double title_similarity(std::string_view a, std::string_view b) {
    const auto left = bare(a);
    const auto right = bare(b);
    if (left.empty() || right.empty()) {
        return 0;
    }
    if (left == right) {
        return 1;
    }
    if (left.size() < 2 || right.size() < 2) {
        return 0;
    }
    // Shared letter pairs, out of all of them.
    std::multiset<std::string> pairs;
    for (std::size_t i = 0; i + 1 < left.size(); ++i) {
        pairs.insert(left.substr(i, 2));
    }
    std::size_t shared = 0;
    for (std::size_t i = 0; i + 1 < right.size(); ++i) {
        if (const auto found = pairs.find(right.substr(i, 2)); found != pairs.end()) {
            pairs.erase(found);
            ++shared;
        }
    }
    const auto score = 2.0 * static_cast<double>(shared)
        / static_cast<double>(left.size() + right.size() - 2);
    // "Game 2" is not a misspelling of "Game".
    return numbers_in(a) == numbers_in(b) ? score : std::min(score, 0.7);
}

GameFileFacts read_game_header(std::string_view head, std::string_view extension) {
    GameFileFacts facts;
    const auto at = [&head](std::size_t offset, std::string_view text) {
        return head.size() >= offset + text.size() && head.substr(offset, text.size()) == text;
    };
    if (extension == "nsp" || extension == "nsz") {
        // A ticket or its certificate is named after the title it unlocks.
        static const std::regex kTicket("^(0100[0-9a-fA-F]{12})[0-9a-fA-F]{16}\\.(?:tik|cert)$");
        for (const auto& entry : read_nsp_entries(head)) {
            facts.full_size = std::max<std::uintmax_t>(facts.full_size, entry.offset + entry.bytes);
            if (facts.title_id.empty()) {
                facts.title_id = upper(first_match(entry.name, kTicket));
            }
        }
    } else if (extension == "xci" && at(0x100, "HEAD") && head.size() >= 0x11c) {
        facts.full_size = (number_at(head, 0x118, 4) + 1) * 0x200;
    } else if (extension == "iso") {
        if (at(0x1c, "\xc2\x33\x9f\x3d")) {
            facts.system_key = "gamecube";
        } else if (at(0x18, "\x5d\x1c\x9e\xa3")) {
            facts.system_key = "wii";
        } else if (at(0x8001, "CD001")) {
            facts.system_key = at(0x8008, "PSP GAME") ? "psp" : at(0x8008, "PLAYSTATION") ? "ps2" : "";
        }
    } else if (extension == "rvz" && at(0, "RVZ\x01") && head.size() >= 0x4c) {
        const auto disc = number_at(head, 0x48, 4, true);
        facts.system_key = disc == 1 ? "gamecube" : disc == 2 ? "wii" : "";
    } else if (extension == "chd" && at(0, "MComprHD") && head.size() >= 40
               && number_at(head, 12, 4, true) == 5) {
        // More than any CD holds, so a DVD or a PSP disc. PSP discs hold up to 1.8 GB and are
        // packed in blocks of 2048. Anything else that fits more than one system stays the
        // user's call.
        const auto bytes = number_at(head, 32, 8, true);
        const auto block = head.size() >= 60 ? number_at(head, 56, 4, true) : 0;
        if (bytes > 1'900'000'000 || (bytes > 900'000'000 && block != 2048)) {
            facts.system_key = "ps2";
        }
    }
    return facts;
}

std::size_t games_on_cartridge(std::string_view partition) {
    if (partition.size() < 16 || partition.substr(0, 4) != "HFS0") {
        return 0;
    }
    const auto count = number_at(partition, 4, 4);
    const auto names = 16 + count * 0x40;
    const auto end = names + number_at(partition, 8, 4);
    if (count > 512 || end > partition.size()) {
        return 0;
    }
    // One of these per game, update and DLC; the last two come with a ticket as well.
    std::size_t contents = 0;
    std::size_t tickets = 0;
    for (std::uint64_t i = 0; i < count; ++i) {
        const auto at = names + number_at(partition, 16 + i * 0x40 + 16, 4);
        if (at < end) {
            const auto name = partition.substr(at, std::min<std::uint64_t>(partition.find('\0', at), end) - at);
            contents += name.ends_with(".cnmt.nca") ? 1 : 0;
            tickets += name.ends_with(".tik") ? 1 : 0;
        }
    }
    return contents > tickets ? contents - tickets : 0;
}

std::string incomplete_file_message(const fs::path& file) {
    const auto extension = extension_of(file);
    if (is_archive_file(file) && has_missing_parts(file)) {
        return "This file is incomplete: parts of it are missing. It may still be downloading.";
    }
    if (!is_switch_package(extension)) {
        return {};
    }
    const auto full = read_game_header(read_head(file), extension).full_size;
    const auto bytes = size_of(file);
    return bytes >= full ? std::string{}
                         : "This file is incomplete: it has " + std::to_string(bytes / 1'000'000) + " of " +
            std::to_string(full / 1'000'000) + " MB. It may still be downloading or unpacking.";
}

GameCompanions companions_of(const fs::path& source) {
    if (extension_of(source) == "m3m") {
        std::string error;
        const auto map = parse_m3m_playlist(source, &error);
        if (!map) {
            throw std::runtime_error(file_name(source) + ": " + error);
        }
        const auto rom = fs::path(map->rom).lexically_normal();
        if (rom.is_absolute() || *rom.begin() == "..") {
            throw std::runtime_error(file_name(source) + " points outside its own folder: " + map->rom);
        }
        return {{rom}, {lower_name(rom)}};
    }
    const auto folder = source.parent_path();
    return collect_companions(source, {
        [&](const fs::path& name) { return is_file(folder / name); },
        [&](const fs::path& name) {
            std::ifstream in(folder / name, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        },
    });
}

GameImportFindings recognise_games(
    const std::vector<fs::path>& paths,
    const GameImportOptions& options,
    const std::atomic<bool>* stop) {
    GameImportFindings findings;
    std::vector<fs::path> files;
    bool from_folder = false;
    for (const auto& path : paths) {
        std::error_code ec;
        if (!fs::is_directory(path, ec)) {
            files.push_back(path);
            continue;
        }
        from_folder = true;
        std::vector<fs::path> inside;
        auto it = fs::directory_iterator(path, ec);
        for (; !ec && it != fs::directory_iterator(); it.increment(ec)) {
            if (is_file(it->path())) {
                inside.push_back(it->path());
            }
        }
        if (ec) {
            findings.notes.push_back("Could not read " + path.string() + ": " + ec.message());
        }
        std::sort(inside.begin(), inside.end());
        files.insert(files.end(), inside.begin(), inside.end());
    }

    std::vector<Item> items;
    std::set<fs::path> covered;
    for (auto& result : look_at_files(files, stop)) {
        std::move(result.items.begin(), result.items.end(), std::back_inserter(items));
        covered.insert(result.covers.begin(), result.covers.end());
        findings.notes.insert(findings.notes.end(), result.notes.begin(), result.notes.end());
    }
    std::erase_if(items, [&](const Item& item) {
        return item.member.empty() && covered.contains(item.source.lexically_normal());
    });

    // The same file both unpacked and still in its archive: use the unpacked one, if
    // it finished.
    std::map<std::string, std::uintmax_t> loose;
    std::map<std::string, std::uintmax_t> packed;
    for (const auto& item : items) {
        (item.member.empty() ? loose : packed).emplace(lower_name(item.name), item.bytes);
    }
    std::erase_if(items, [&](const Item& item) {
        const auto name = lower_name(item.name);
        const auto here = loose.find(name);
        const auto there = packed.find(name);
        if (here == loose.end() || there == packed.end()) {
            return false;
        }
        const bool finished = here->second >= there->second;
        if (item.member.empty() && !finished) {
            findings.notes.push_back(file_name(item.name) + " is only partly unpacked, so the archive is used instead.");
        }
        return item.member.empty() ? !finished : finished;
    });

    if (from_folder) {
        // Pointed at the library itself: only what is new matters.
        GameMetaStore store;
        const auto before = items.size();
        std::erase_if(items, [&](const Item& item) {
            const auto inside = import_library_path(item.source, options.rom_root);
            return inside && store.find_by_content_path(inside->string()).has_value();
        });
        if (const auto known = before - items.size(); known > 0) {
            findings.notes.push_back(std::to_string(known) + " already registered.");
        }
    }

    std::vector<Item> games;
    std::vector<Item> addons;
    for (auto& item : items) {
        (item.kind == Item::Kind::Game ? games : addons).push_back(std::move(item));
    }
    std::vector<Item> kept;
    for (const auto& game : games) {
        if (is_transfer_tool(game, games)) {
            findings.notes.push_back(
                "Left out " + file_name(game.name) + ": it is a tool for moving saves between consoles, "
                "not a game. Choose the file itself to register it anyway.");
        } else {
            kept.push_back(game);
        }
    }
    games = std::move(kept);
    const auto cartridges = find_cartridges(games, addons, findings.notes);
    std::set<const Item*> on_cartridge;
    for (const auto& cartridge : cartridges) {
        for (const auto& files : cartridge.addons) {
            on_cartridge.insert(files.begin(), files.end());
        }
    }
    std::map<int, std::vector<const Item*>> addons_of;
    for (const auto& addon : addons) {
        if (!on_cartridge.contains(&addon)) {
            addons_of[game_for_addon(addon, games)].push_back(&addon);
        }
    }
    for (std::size_t i = 0; i < games.size(); ++i) {
        const auto cartridge = std::find_if(
            cartridges.begin(), cartridges.end(), [i](const auto& one) { return one.game == i; });
        if (cartridge != cartridges.end()) {
            for (const auto& files : cartridge->addons) {
                // The cartridge is named after the collection, the update after its game.
                const auto update = std::find_if(files.begin(), files.end(), [](const Item* item) {
                    return item->kind == Item::Kind::Update;
                });
                const auto& named = update != files.end() ? **update : *files.front();
                auto request = request_for(games[i], options);
                request.rom_has_several_games = true;
                request.title_id = base_title_id(named.facts.title_id);
                request.display_name = best_title(named);
                request.version.clear();
                request.language = named.parts.language.empty() ? request.language : named.parts.language;
                request.region = named.parts.region.empty() ? request.region : named.parts.region;
                attach_addons(request, files, findings.notes);
                findings.games.push_back(std::move(request));
            }
            continue;
        }
        auto request = request_for(games[i], options);
        attach_addons(request, addons_of[static_cast<int>(i)], findings.notes);
        findings.games.push_back(std::move(request));
    }
    for (const auto* orphan : addons_of[-1]) {
        findings.orphan_addons.push_back(addon_for(*orphan));
        findings.notes.push_back(
            file_name(orphan->name) + (orphan->kind == Item::Kind::Update ? " is an update" : " is DLC") +
            ", but its game was not found with it.");
    }
    return findings;
}

} // namespace archstreamer
