#include "host/catalog/game_import.hpp"

#include "common/dlc_paths.hpp"
#include "common/game_identity.hpp"
#include "common/m3m_playlist.hpp"
#include "host/catalog/game_catalog_scanner.hpp"
#include "host/catalog/game_meta_store.hpp"
#include "host/catalog/game_recognition.hpp"
#include "host/emulators/archive_tool.hpp"
#include "host/emulators/libretro_core_registry.hpp"
#include "host/emulators/nds/melonds_backend.hpp"
#include "host/emulators/standalone_emulator.hpp"
#include "host/emulators/switch/switch_content_format.hpp"
#include "host/emulators/switch_save_share.hpp"
#include "import_util.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace archstreamer {
namespace fs = std::filesystem;
using namespace import_util;
namespace {

struct Cancelled {};

// Order shown to the user. gb-gbc is a grouping, not a system a file belongs to.
constexpr const char* kSystemKeys[] = {
    "gb", "gbc", "gba", "nds", "3ds", "nes", "snes", "n64", "gamecube", "wii",
    "switch", "ps1", "ps2", "psp", "pce", "sega-8-16",
};

std::string default_system_folder(const std::string& system_key) {
    // The scan recognises this system by console name, not by our key.
    return system_key == "sega-8-16" ? "Genesis" : dlc_system_folder_name(system_key);
}

bool scan_reads_as(const fs::path& path, const std::string& system_key) {
    return infer_system_key_from_path(path) == system_key;
}

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
}

std::string quoted(const std::string& value) {
    return "“" + value + "”";
}

fs::path meta_root_of(const GameImportOptions& options) {
    return options.meta_root.empty() ? default_metadata_root_for(options.rom_root)
                                     : options.meta_root;
}

/** Names the scan hides because this playlist or .m3m stands for them. */
std::vector<std::string> hidden_names(const fs::path& path) {
    std::vector<std::string> names;
    const auto extension = normalized_extension(path);
    if (extension == "m3u") {
        for (const auto& member : parse_m3u_member_basenames(path)) {
            names.push_back(lower_string(member));
        }
    } else if (extension == "m3m") {
        if (const auto rom = parse_m3m_rom_basename(path)) {
            names.push_back(lower_string(*rom));
        }
    }
    return names;
}

/** The name a compressed Switch file has once decompressed; any other name as it is. */
fs::path decompressed_name(fs::path name) {
    if (is_compressed_switch_container(name)) {
        name.replace_extension(normalized_extension(name) == "xcz" ? ".xci" : ".nsp");
    }
    return name;
}

fs::path dlc_root_of(const GameImportOptions& options) {
    return options.dlc_root.empty() ? default_dlc_root_for(options.rom_root) : options.dlc_root;
}

/** Undoes finished steps in reverse unless commit() is reached. */
class Undo {
public:
    ~Undo() {
        for (auto it = steps_.rbegin(); it != steps_.rend(); ++it) {
            (*it)();
        }
    }
    void add(std::function<void()> step) { steps_.push_back(std::move(step)); }
    void commit() { steps_.clear(); }

private:
    std::vector<std::function<void()>> steps_;
};

void make_folders(const fs::path& folder, Undo& undo) {
    if (folder.empty() || path_exists(folder)) {
        return;
    }
    make_folders(folder.parent_path(), undo);
    if (fs::create_directory(folder)) {
        undo.add([folder] {
            std::error_code ec;
            fs::remove(folder, ec); // Only succeeds while it is empty.
        });
    }
}

void write_text(const fs::path& path, const std::string& text, Undo& undo) {
    std::optional<std::string> before;
    if (is_file(path)) {
        std::ifstream in(path, std::ios::binary);
        before.emplace(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    make_folders(path.parent_path(), undo);
    undo.add([path, before] {
        std::error_code ec;
        if (before) {
            std::ofstream(path, std::ios::binary | std::ios::trunc) << *before;
        } else {
            fs::remove(path, ec);
        }
    });
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
    out.close();
    if (!out) {
        throw std::runtime_error("Could not write " + path.string());
    }
}

void rename_file(const fs::path& from, const fs::path& to, Undo& undo) {
    fs::rename(from, to);
    undo.add([from, to] {
        std::error_code ec;
        fs::rename(to, from, ec);
    });
}

/** Copy under a name the scan ignores, then give it its real one. */
void copy_in(
    const fs::path& from,
    const fs::path& to,
    Undo& undo,
    const std::function<void(std::uintmax_t)>& copied) {
    auto part = to;
    part += ".archstreamer-part";
    undo.add([part] {
        std::error_code ec;
        fs::remove(part, ec);
    });
    std::ifstream in(from, std::ios::binary);
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    if (!in) {
        throw std::runtime_error("Could not read " + from.string());
    }
    std::vector<char> buffer(4 * 1024 * 1024);
    std::uintmax_t total = 0;
    while (out && in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = in.gcount();
        out.write(buffer.data(), count);
        total += static_cast<std::uintmax_t>(count);
        copied(static_cast<std::uintmax_t>(count));
    }
    out.close();
    if (in.bad() || !in.eof()) {
        throw std::runtime_error("Could not read all of " + from.string());
    }
    if (!out || total != fs::file_size(from) || total != size_of(part)) {
        throw std::runtime_error("Could not write all of " + to.string() + " (is the disk full?)");
    }
    fs::rename(part, to);
    undo.add([to] {
        std::error_code ec;
        fs::remove(to, ec);
    });
}

/** Bytes that registering this file reports as progress. */
std::uintmax_t work_for(const GameImportFile& file) {
    if (file.in_place) {
        return 0;
    }
    const auto unpacking = (file.member.empty() ? 0 : 1) + (file.compressed ? 1 : 0);
    return file.bytes * static_cast<std::uintmax_t>(std::max(unpacking, 1));
}

std::uintmax_t bytes_in(const fs::path& folder) {
    std::uintmax_t bytes = 0;
    std::error_code ec;
    auto it = fs::recursive_directory_iterator(folder, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        bytes += is_file(it->path()) ? size_of(it->path()) : 0;
    }
    return bytes;
}

/**
 * Unpacks one game's files into a folder beside the library, so that putting them in
 * place is a rename and the scan never sees half a file. Removes the folder at the end.
 */
class Unpacker {
public:
    Unpacker(
        const fs::path& beside,
        const std::function<void(const std::string&, std::uintmax_t)>& begin,
        const std::function<void(std::uintmax_t)>& advance)
        : root_(beside / (".archstreamer-import-" + std::to_string(
              std::chrono::steady_clock::now().time_since_epoch().count()))),
          begin_(begin),
          advance_(advance) {}
    ~Unpacker() {
        std::error_code ec;
        fs::remove_all(root_, ec);
    }
    Unpacker(const Unpacker&) = delete;
    Unpacker& operator=(const Unpacker&) = delete;

    /** Unpack every file that needs it. Each archive is read once: solid ones are slow. */
    void unpack(const std::vector<GameImportFile>& files) {
        std::map<fs::path, std::vector<const GameImportFile*>> archives;
        for (const auto& file : files) {
            if (!file.member.empty()) {
                archives[file.from].push_back(&file);
            }
        }
        for (const auto& [archive, members] : archives) {
            const auto folder = next_folder();
            std::vector<std::string> entries;
            std::uintmax_t bytes = 0;
            for (const auto* file : members) {
                entries.push_back(file->member);
                bytes += file->bytes;
            }
            begin_("Unpacking " + members.front()->what, bytes);
            run(folder, bytes, "Could not unpack " + file_name(archive), [&](const ProgramPoll& poll) {
                return extract_archive(archive, entries, folder, poll);
            });
            for (const auto* file : members) {
                const auto path = folder / file->member;
                std::error_code ec;
                if (fs::is_symlink(path, ec) || !is_file(path) || size_of(path) != file->bytes) {
                    throw std::runtime_error(
                        file->member + " did not unpack completely from " + file_name(archive));
                }
                ready_[file] = path;
            }
        }
        for (const auto& file : files) {
            if (file.compressed) {
                decompress(file);
            }
        }
    }

    /** Where this file was unpacked to; empty when it did not need it. */
    fs::path path_of(const GameImportFile& file) const {
        const auto found = ready_.find(&file);
        return found == ready_.end() ? fs::path{} : found->second;
    }

private:
    fs::path next_folder() {
        const auto folder = root_ / std::to_string(count_++);
        fs::create_directories(folder);
        return folder;
    }

    void decompress(const GameImportFile& file) {
        const auto tool = find_program({"nsz"});
        const auto packed = path_of(file);
        const auto source = packed.empty() ? file.from : packed;
        const auto folder = next_folder();
        begin_("Decompressing " + file.what, file.bytes);
        run(folder, file.bytes, "nsz could not decompress " + file_name(source)
                + ". It needs your console's keys in ~/.switch/prod.keys",
            [&](const ProgramPoll& poll) {
                return tool && run_program(
                    {tool->string(), "-D", source.string(), "-o", folder.string()}, poll) == 0;
            });
        fs::path result;
        for (const auto& entry : fs::directory_iterator(folder)) {
            const auto extension = normalized_extension(entry.path());
            if (extension == "nsp" || extension == "xci") {
                result = entry.path();
            }
        }
        if (!is_file(result) || !incomplete_file_message(result).empty()) {
            throw std::runtime_error("nsz did not finish decompressing " + file_name(source));
        }
        if (!packed.empty()) {
            std::error_code ec;
            fs::remove(packed, ec); // Ours, and as large as the game.
        }
        ready_[&file] = result;
    }

    void run(
        const fs::path& folder,
        std::uintmax_t bytes,
        const std::string& failure,
        const std::function<bool(const ProgramPoll&)>& program) {
        std::uintmax_t counted = 0;
        bool cancelled = false;
        const bool ok = program([&] {
            const auto written = std::clamp(bytes_in(folder), counted, std::max(bytes, counted));
            try {
                advance_(written - counted);
            } catch (const Cancelled&) {
                cancelled = true;
            }
            counted = written;
            return !cancelled;
        });
        if (cancelled) {
            throw Cancelled{};
        }
        if (!ok) {
            throw std::runtime_error(failure + ".");
        }
        advance_(bytes - counted);
    }

    fs::path root_;
    const std::function<void(const std::string&, std::uintmax_t)>& begin_;
    const std::function<void(std::uintmax_t)>& advance_;
    std::map<const GameImportFile*, fs::path> ready_;
    int count_ = 0;
};

/** The launcher only reads the files a manifest lists, once there is one that lists any. */
void add_to_manifest(const GameImportPlan& plan, Undo& undo) {
    const auto path = plan.addon_folder / "manifest.json";
    if (plan.addon_folder.empty() || !is_file(path)) {
        return;
    }
    std::ifstream in(path);
    auto doc = nlohmann::json::parse(in, nullptr, false);
    if (!doc.is_object() || !doc.contains("nsps") || !doc["nsps"].is_array() || doc["nsps"].empty()) {
        return;
    }
    for (const auto& file : plan.files) {
        const auto name = file_name(file.to);
        if (file.to.parent_path() == plan.addon_folder
            && std::find(doc["nsps"].begin(), doc["nsps"].end(), name) == doc["nsps"].end()) {
            doc["nsps"].push_back(name);
        }
    }
    write_text(path, doc.dump(2) + '\n', undo);
}

std::string meta_json_for(const GameImportPlan& plan) {
    auto doc = nlohmann::json::object();
    // Keep fields we do not manage.
    for (const auto& path : {plan.old_meta_path, plan.meta_path}) {
        if (!path.empty() && is_file(path)) {
            std::ifstream in(path);
            doc = nlohmann::json::parse(in, nullptr, false);
            if (!doc.is_object()) {
                doc = nlohmann::json::object();
            }
            break;
        }
    }
    const auto& info = plan.info;
    doc["name"] = info.display_name;
    doc["system_name"] = info.system_name;
    doc["system_key"] = info.system_key;
    doc["canonical_name"] = info.canonical_name;
    doc["version"] = info.version;
    doc["language"] = info.language;
    if (info.region != "unknown") {
        doc["region"] = info.region;
    } else {
        doc.erase("region");
    }
    doc["modes"] = {
        {"single", info.supports_singleplayer},
        {"multi", info.supports_multiplayer},
    };
    doc["min_players"] = info.min_players;
    doc["max_players"] = info.max_players;
    return doc.dump(2) + '\n';
}

} // namespace

std::optional<fs::path> import_library_path(const fs::path& path, const fs::path& rom_root) {
    std::error_code ec;
    const auto root = fs::weakly_canonical(rom_root, ec);
    if (ec) {
        return std::nullopt;
    }
    // Resolve the folder only: a linked file is still named by its link.
    const auto folder = fs::weakly_canonical(fs::absolute(path, ec).parent_path(), ec);
    if (ec) {
        return std::nullopt;
    }
    const auto relative = folder.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..") {
        return std::nullopt;
    }
    return (rom_root / relative / path.filename()).lexically_normal();
}

struct GameImportContext::Library {
    LibretroCoreRegistry registry = LibretroCoreRegistry::ubuntu_defaults();
    GameMetaStore store;
    std::vector<GameMetaRecord> known_games;
    /** Lowercased name of every file in the library -> one place it is. */
    std::unordered_map<std::string, fs::path> names;
    /** Lowercased name of every playlist member -> the playlist. */
    std::unordered_map<std::string, fs::path> members;
    std::set<std::string> systems_with_emulator;
    std::string problem;

    GameImportPlan plan(const GameImportRequest& request, const GameImportOptions& options) const;
    /** An existing folder the scan reads as this system, else the usual name. */
    fs::path system_folder(
        const fs::path& rom_root,
        const std::string& system_key,
        const std::string& extension) const;
};

GameImportContext::GameImportContext(GameImportOptions options)
    : options_(std::move(options)), library_(std::make_unique<Library>()) {
    std::error_code ec;
    if (options_.rom_root.empty() || !fs::is_directory(options_.rom_root, ec)) {
        library_->problem = "Set the Games folder in Paths first; this one does not exist: "
            + options_.rom_root.string();
        return;
    }
    if (!library_->store.ready()) {
        library_->problem = "The game database could not be opened.";
        return;
    }
    library_->known_games = library_->store.list_games();
    auto it = fs::recursive_directory_iterator(options_.rom_root, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!is_file(it->path())) {
            continue;
        }
        library_->names.emplace(lower_name(it->path()), it->path());
        for (const auto& name : hidden_names(it->path())) {
            library_->members.emplace(name, it->path());
        }
    }
    if (ec) {
        library_->problem = "Could not read the Games folder: " + ec.message();
        return;
    }
    for (const std::string key : kSystemKeys) {
        const bool found = key == "switch" ? resolve_switch_runtime().has_value()
            : library_->registry.system_core(key).has_value()
                || (key == "nds" && resolve_melonds_runtime().has_value());
        if (found) {
            library_->systems_with_emulator.insert(key);
        }
    }
}

GameImportContext::~GameImportContext() = default;

fs::path GameImportContext::Library::system_folder(
    const fs::path& rom_root,
    const std::string& system_key,
    const std::string& extension) const {
    std::vector<fs::path> matches;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(rom_root, ec)) {
        std::error_code entry_ec;
        if (entry.is_directory(entry_ec) && scan_reads_as(entry.path() / ("x." + extension), system_key)) {
            matches.push_back(entry.path());
        }
    }
    const auto usual = rom_root / default_system_folder(system_key);
    if (matches.empty() || std::find(matches.begin(), matches.end(), usual) != matches.end()) {
        return usual;
    }
    return *std::min_element(matches.begin(), matches.end());
}

GameImportPlan GameImportContext::Library::plan(
    const GameImportRequest& request,
    const GameImportOptions& options) const {
    GameImportPlan plan;
    const auto problem = [&plan](std::string text) { plan.problems.push_back(std::move(text)); };

    if (request.source.empty()) {
        problem("Choose the game's file.");
        return plan;
    }
    if (!is_file(request.source)) {
        problem("There is no such file.");
        return plan;
    }
    if (!request.problem.empty()) {
        problem(request.problem);
        return plan;
    }
    // The game's own file: source, or what is inside it.
    const bool in_archive = !request.member.empty();
    const auto payload = in_archive ? fs::path(request.member).filename() : request.source.filename();
    const bool compressed = is_compressed_switch_container(payload);
    const auto systems = import_systems_for(payload);
    if (systems.empty()) {
        problem("No system here reads this type of file (" +
                payload.extension().string() + ").");
        return plan;
    }
    const auto system = std::find_if(systems.begin(), systems.end(), [&](const auto& candidate) {
        return candidate.key == request.system_key;
    });
    if (system == systems.end()) {
        problem("Choose the system.");
        return plan;
    }
    if (!systems_with_emulator.contains(system->key)) {
        problem("No " + system->name + " emulator is installed, so the host could not run it.");
    }

    // The game as the scan will read it back from the Meta JSON.
    auto& info = plan.info;
    info.system_key = system->key;
    info.system_name = system->name;
    info.display_name = trimmed(request.display_name);
    info.version = catalog_version_normalize(canonical_token(request.version));
    info.language = trimmed(request.language).empty() ? "en" : request.language;
    info.region = request.region;
    info.supports_singleplayer = request.supports_singleplayer;
    info.supports_multiplayer = request.supports_multiplayer;
    info.min_players = request.min_players;
    info.max_players = request.max_players;
    strip_matching_version_label(info.display_name, info.version);
    if (info.display_name.empty()) {
        problem("Enter the name.");
        return plan;
    }
    if (info.display_name.find_first_of("/\\\n\r\t") != std::string::npos
        || info.display_name.front() == '.') {
        problem("The name becomes the file name, so it cannot contain / or \\ or start with a dot.");
        return plan;
    }
    if (!info.supports_singleplayer && !info.supports_multiplayer) {
        problem("Tick singleplayer, multiplayer or both.");
    }
    if (!valid_game_player_limits(info.min_players, info.max_players)) {
        problem("Players must go from 1 to " + std::to_string(MaxRetroArchPorts) +
                ", with the most at least the fewest.");
    }
    finalize_game_identity(info);
    const auto stem = catalog_rom_stem_for(info.display_name, info.version);

    // Where it is now.
    auto source = request.source;
    // Something to unpack makes a new file, wherever it is itself.
    const auto inside = in_archive || compressed ? std::nullopt
                                                 : import_library_path(source, options.rom_root);
    if (inside) {
        plan.in_library = true;
        source = *inside;
        if (const auto row = store.find_by_content_path(source.string())) {
            problem("Already registered as " +
                    quoted(catalog_label_for(row->display_name, row->version)) + ".");
            return plan;
        }
        if (const auto member = members.find(lower_name(source)); member != members.end()) {
            problem("Already part of " + file_name(member->second) + "; register that file instead.");
            return plan;
        }
    } else if (std::error_code ec; options.move_files && fs::is_symlink(source, ec)) {
        problem("This is a link to a file elsewhere. Copy it instead of moving it.");
        return plan;
    }
    const auto unpacked = decompressed_name(payload);
    const auto extension = normalized_extension(unpacked);
    const auto suffix = unpacked.extension().string();
    if (in_archive && !find_7z()) {
        problem("Unpacking this needs the 7z program, which is not installed.");
    }
    if (!in_archive) {
        if (const auto incomplete = incomplete_file_message(source); !incomplete.empty()) {
            problem(incomplete);
        }
    }
    bool any_compressed = compressed;

    GameCompanions companions;
    if (in_archive) {
        for (const auto& member : request.member_companions) {
            companions.files.emplace_back(member.relative);
            if (extension == "m3u") {
                companions.hides.push_back(lower_name(member.relative));
            }
        }
    } else {
        try {
            companions = companions_of(source);
        } catch (const std::exception& error) {
            problem(error.what());
            return plan;
        }
    }
    const auto main_file = [&](fs::path to) {
        GameImportFile file;
        file.from = source;
        file.to = std::move(to);
        file.bytes = in_archive ? request.member_bytes : size_of(source);
        file.member = request.member;
        file.compressed = compressed;
        file.in_place = plan.in_library;
        return file;
    };

    // Where it goes. A game of several files gets its own folder: track names repeat.
    auto folder = plan.in_library ? source.parent_path()
                                  : system_folder(options.rom_root, system->key, extension);
    if (!plan.in_library && !companions.files.empty()) {
        folder /= stem;
    }
    const bool writes_m3m = system->key == "switch" && extension != "m3m"
        && (request.switch_addons || !request.addons.empty());
    plan.catalog_path = (folder / (stem + (writes_m3m ? ".m3m" : suffix))).lexically_normal();
    if (!scan_reads_as(plan.catalog_path, system->key)) {
        problem(plan.in_library
                    ? "It is in a library folder that is not read as " + system->name +
                        ". Move it to the " + default_system_folder(system->key) + " folder first."
                    : "The Games folder's own path hides the " + system->name + " folder.");
        return plan;
    }

    if (writes_m3m) {
        // The .m3m names the ROM, so the ROM can keep its own name unless that is taken.
        auto rom = plan.in_library ? source : folder / unpacked;
        if (!plan.in_library && names.contains(lower_name(rom))) {
            rom = folder / (stem + suffix);
        }
        if (!plan.in_library) {
            plan.files.push_back(main_file(rom));
        }
        plan.hides.push_back(lower_name(rom));

        const auto title_id = trimmed(request.title_id);
        const auto patch = trimmed(request.patch_title_id).empty()
            ? switch_patch_title_id(title_id)
            : trimmed(request.patch_title_id);
        const auto base = trimmed(request.base).empty() ? info.display_name : trimmed(request.base);
        if (title_id.empty()) {
            problem("Enter the title ID; a game with an update or DLC needs it.");
        } else if (!looks_like_switch_title_id(title_id)) {
            problem("The title ID must be 16 hex digits starting with 0100.");
        } else if (switch_patch_title_id(title_id).empty()) {
            problem("That title ID belongs to an update or DLC. Choose the base game.");
        } else if (!looks_like_switch_title_id(patch)) {
            problem("The patch title ID must be 16 hex digits starting with 0100.");
        }
        plan.m3m_text = "TITLE_ID=" + upper(title_id) + "\nROM=" + file_name(rom) +
            "\nPATCH_TITLE_ID=" + upper(patch) + "\nBASE=" + base + "\n";
        if (!request.texture_pack.empty()) {
            if (!path_exists(request.texture_pack)) {
                problem("The texture pack is not there.");
            }
            std::error_code ec;
            const auto pack = fs::weakly_canonical(request.texture_pack, ec);
            const auto relative = pack.lexically_relative(fs::weakly_canonical(folder, ec));
            plan.m3m_text +=
                "TEXTURE_PACK=" + (relative.empty() ? pack : relative).generic_string() + "\n";
        }
        if (std::count(plan.m3m_text.begin(), plan.m3m_text.end(), '\n')
            != (request.texture_pack.empty() ? 4 : 5)) {
            problem("The Switch fields must each fit on one line.");
        }
    } else {
        if (source != plan.catalog_path) {
            plan.files.push_back(main_file(plan.catalog_path));
        }
        if (!plan.in_library) {
            for (std::size_t i = 0; i < companions.files.size(); ++i) {
                GameImportFile file;
                file.to = folder / companions.files[i];
                file.what = companions.files.size() == 1
                    ? "the disc data"
                    : "file " + std::to_string(i + 1) + " of " + std::to_string(companions.files.size());
                if (in_archive) {
                    file.from = source;
                    file.member = request.member_companions[i].entry;
                    file.bytes = request.member_companions[i].bytes;
                } else {
                    file.from = source.parent_path() / companions.files[i];
                    file.bytes = size_of(file.from);
                }
                plan.files.push_back(std::move(file));
            }
            plan.hides = companions.hides;
            if (extension == "m3m") {
                const auto map = parse_m3m_playlist(source);
                if (map && !map->texture_pack.empty() && fs::path(map->texture_pack).is_relative()) {
                    problem("Its texture pack is found relative to where the .m3m is now. "
                            "Choose the game file instead and pick the pack again.");
                }
            }
        }
    }
    if (writes_m3m && !request.addons.empty()) {
        plan.addon_folder = catalog_dlc_game_directory(dlc_root_of(options), "switch", info.id);
        std::set<std::string> ids;
        std::size_t updates = 0;
        const auto dlc = static_cast<std::size_t>(std::count_if(
            request.addons.begin(), request.addons.end(), [](const auto& addon) { return !addon.update; }));
        std::size_t dlc_seen = 0;
        for (const auto& addon : request.addons) {
            const auto name = addon.member.empty() ? file_name(addon.source)
                                                   : file_name(fs::path(addon.member));
            if (!looks_like_switch_title_id(addon.title_id)) {
                problem("Could not read which game this is for: " + name);
                continue;
            }
            const auto id = std::stoull(addon.title_id, nullptr, 16);
            const auto game = trimmed(request.title_id);
            if (looks_like_switch_title_id(game) && (id & ~0x1FFFull) != std::stoull(game, nullptr, 16)) {
                problem("This is for another game (" + upper(addon.title_id) + "): " + name);
            }
            if (!ids.insert(upper(addon.title_id)).second) {
                problem("There are two files for " + upper(addon.title_id) + ". Keep one of them.");
                continue;
            }
            if (!is_file(addon.source)) {
                problem("There is no such file: " + addon.source.string());
                continue;
            }
            if (addon.member.empty()) {
                if (const auto incomplete = incomplete_file_message(addon.source); !incomplete.empty()) {
                    problem(name + ": " + incomplete);
                }
            } else if (!in_archive && !find_7z()) {
                problem("Unpacking " + name + " needs the 7z program, which is not installed.");
            }
            // The launcher finds these by the game's name, the id and the tag.
            GameImportFile file;
            file.from = addon.source;
            file.member = addon.member;
            file.what = addon.update ? "the update"
                                     : "DLC " + std::to_string(++dlc_seen) + " of " + std::to_string(dlc);
            file.bytes = addon.bytes;
            file.compressed = is_compressed_switch_container(name);
            file.to = plan.addon_folder /
                (info.display_name + " [" + upper(addon.title_id) + "]"
                 + (addon.update && !addon.version.empty() ? "[v" + addon.version + "]" : std::string{})
                 + (addon.update ? "[UPD]" : "[DLC]") + ".nsp");
            any_compressed |= file.compressed;
            updates += addon.update ? 1 : 0;
            if (is_file(file.to) && !file.compressed && size_of(file.to) == file.bytes) {
                continue; // Left from an earlier registration of the same game.
            }
            plan.files.push_back(std::move(file));
        }
        plan.notes.push_back(
            "Adds " + std::string(updates > 0 ? "the update" : "") + (updates > 0 && dlc > 0 ? " and " : "")
            + (dlc > 0 ? std::to_string(dlc) + " DLC" : "") + " in " + plan.addon_folder.string());
    }
    if (any_compressed && !find_program({"nsz"})) {
        problem("Decompressing .nsz and .xcz needs the nsz program, which is not installed.");
    }

    // Anything in the way?
    for (const auto& file : plan.files) {
        if (path_exists(file.to) && !same_file(file.from, file.to)) {
            problem("There is already a file at " + file.to.string() +
                    ". Change the name or version.");
        }
    }
    if (writes_m3m && path_exists(plan.catalog_path)) {
        problem("There is already a file at " + plan.catalog_path.string() +
                ". Change the name or version.");
    }
    if (const auto member = members.find(lower_name(plan.catalog_path)); member != members.end()) {
        problem(file_name(plan.catalog_path) + " is the name of a file inside " +
                file_name(member->second) + ", so the catalog would hide it. Change the name.");
    }
    if (!plan.in_library) {
        for (const auto& name : plan.hides) {
            if (const auto taken = names.find(name); taken != names.end()) {
                problem("The library already has " + taken->second.string() +
                        ", which this would hide from the catalog.");
            }
        }
    }
    if (const auto row = store.match_scanned_game(info, plan.catalog_path)) {
        const auto label = quoted(catalog_label_for(row->display_name, row->version));
        if (is_file(row->content_path)) {
            problem("The catalog already has " + label + " at " + row->content_path +
                    ". Change the name or version.");
        } else if (row->game_id != info.id) {
            problem("The catalog still lists " + label +
                    ", whose file is gone, and would treat this as that game. Delete that entry first.");
        } else {
            plan.notes.push_back("Takes over the catalog entry " + label + ", whose file is gone.");
        }
    } else {
        for (const auto& game : known_games) {
            const auto similarity = game.system_key == info.system_key
                ? title_similarity(game.display_name, info.display_name)
                : 0.0;
            if (similarity >= 0.85 && game.display_name != info.display_name) {
                plan.notes.push_back(
                    "Looks like " + quoted(catalog_label_for(game.display_name, game.version)) +
                    ", which is already in the catalog. Use the same name if it is another version of it.");
                break;
            }
        }
    }

    const auto meta_root = meta_root_of(options);
    plan.meta_path = metadata_path_for(options.rom_root, meta_root, plan.catalog_path);
    if (plan.in_library && !writes_m3m) {
        const auto old_meta = resolve_existing_rom_meta(options.rom_root, meta_root, source);
        if (!old_meta.empty()) {
            // Stay beside the ROM if that is where it was. stem may contain dots.
            plan.meta_path = old_meta.parent_path() / (stem + ".json");
            if (old_meta != plan.meta_path) {
                plan.old_meta_path = old_meta;
                if (path_exists(plan.meta_path) && !same_file(old_meta, plan.meta_path)) {
                    problem("There is already a file at " + plan.meta_path.string() + ".");
                }
            }
        }
    }
    if (plan.in_library && source != plan.catalog_path && !writes_m3m) {
        plan.notes.push_back(
            "Already in the library: renamed to " + file_name(plan.catalog_path) + ", not copied.");
    }
    return plan;
}

std::vector<GameImportPlan> GameImportContext::plan(
    const std::vector<GameImportRequest>& requests) const {
    std::vector<GameImportPlan> plans(requests.size());
    if (!library_->problem.empty()) {
        for (auto& plan : plans) {
            plan.problems.push_back(library_->problem);
        }
        return plans;
    }

    std::map<std::string, std::size_t> claimed;
    const auto clash = [&claimed](const std::string& what, std::size_t index) {
        const auto [it, added] = claimed.emplace(what, index);
        return !added && it->second != index;
    };
    std::uintmax_t bytes = 0;
    for (std::size_t i = 0; i < requests.size(); ++i) {
        auto& plan = plans[i];
        plan = library_->plan(requests[i], options_);
        if (plan.catalog_path.empty()) {
            continue;
        }
        // Two builds may share a name, but not a name and a version.
        bool repeated = clash(
            "game\n" + plan.info.system_key + '\n'
                + catalog_content_stem_for(plan.info.display_name, plan.info.version),
            i);
        repeated |= clash("file\n" + lower_name(plan.catalog_path), i);
        for (const auto& file : plan.files) {
            repeated |= clash("path\n" + lower_string(file.to.string()), i);
            repeated |= clash("source\n" + file.from.string() + '\n' + file.member, i);
            if (!file.in_place && (!options_.move_files || !file.member.empty() || file.compressed)) {
                // A decompressed file is larger, but how much is not known yet.
                bytes += file.compressed ? file.bytes * 3 / 2 : file.bytes;
            }
        }
        for (const auto& name : plan.hides) {
            repeated |= clash("file\n" + name, i);
        }
        if (repeated) {
            plan.problems.push_back("Another game in this list has the same file or name.");
        }
    }

    std::error_code ec;
    const auto space = fs::space(options_.rom_root, ec);
    if (!ec && bytes > space.available) {
        for (auto& plan : plans) {
            if (!plan.files.empty()) {
                plan.problems.push_back("The library's disk does not have room for all of these files.");
            }
        }
    }
    return plans;
}

const std::vector<std::string>& importable_extensions() {
    static const std::vector<std::string> kExtensions{
        "gb", "gbc", "gba", "nds", "zip", "3ds", "cia", "cci", "cxi", "nes", "fds", "sfc",
        "smc", "n64", "z64", "v64", "iso", "gcm", "gcz", "rvz", "wbfs", "wad", "xci", "nsp",
        "nsz", "xcz", "m3m", "cue", "chd", "pbp", "m3u", "cso", "pce", "gen", "smd", "sms", "gg", "sg",
        "7z", "rar",
    };
    return kExtensions;
}

std::vector<ImportSystem> import_systems_for(const fs::path& source) {
    static const auto registry = LibretroCoreRegistry(std::vector<fs::path>{});
    const auto extension = normalized_extension(decompressed_name(source));
    std::vector<ImportSystem> systems;
    if (extension.empty()) {
        return systems;
    }
    for (const std::string key : kSystemKeys) {
        if (scan_reads_as(fs::path(default_system_folder(key)) / ("x." + extension), key)) {
            systems.push_back({key, registry.system_name(key)});
        }
    }
    return systems;
}

std::string switch_patch_title_id(std::string_view title_id) {
    if (!looks_like_switch_title_id(title_id)) {
        return {};
    }
    // A base game's id ends in 13 zero bits; its update sets bit 11, its DLC bit 12.
    const auto value = std::stoull(std::string(title_id), nullptr, 16);
    if ((value & 0x1FFF) != 0) {
        return {};
    }
    char text[17];
    std::snprintf(text, sizeof(text), "%016llX", static_cast<unsigned long long>(value | 0x800));
    return text;
}

GameImportReport register_games(
    const std::vector<GameImportRequest>& requests,
    const GameImportOptions& options,
    const std::function<bool(const GameImportProgress&)>& progress) {
    GameImportReport report;
    // Plan again: the library may have changed since the user was shown one.
    const auto plans = GameImportContext(options).plan(requests);
    GameImportProgress state;
    bool refused = false;
    for (const auto& plan : plans) {
        GameImportOutcome outcome;
        outcome.display_name = catalog_label_for(plan.info.display_name, plan.info.version);
        outcome.catalog_path = plan.catalog_path;
        for (const auto& problem : plan.problems) {
            outcome.message += (outcome.message.empty() ? "" : "\n") + problem;
            refused = true;
        }
        report.games.push_back(std::move(outcome));
        for (const auto& file : plan.files) {
            state.bytes_total += work_for(file);
        }
    }
    if (refused) {
        for (auto& game : report.games) {
            if (game.message.empty()) {
                game.message = "Not registered, because another game in the list has a problem.";
            }
        }
        return report;
    }

    const std::function<void(std::uintmax_t)> advance = [&](std::uintmax_t bytes) {
        state.bytes_done += bytes;
        state.step_done += bytes;
        if (progress && !progress(state)) {
            throw Cancelled{};
        }
    };
    const std::function<void(const std::string&, std::uintmax_t)> begin =
        [&](const std::string& step, std::uintmax_t bytes) {
            state.step = step;
            state.step_done = 0;
            state.step_total = bytes;
            advance(0);
        };
    std::vector<bool> placed(plans.size(), false);
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto& plan = plans[i];
        auto& outcome = report.games[i];
        if (report.cancelled) {
            outcome.message = "Cancelled.";
            continue;
        }
        state.current = outcome.display_name;
        const auto done_before = state.bytes_done;
        std::vector<fs::path> delete_after;
        try {
            Undo undo;
            begin("Starting", 0);
            Unpacker unpacker(options.rom_root.parent_path(), begin, advance);
            unpacker.unpack(plan.files);
            for (const auto& file : plan.files) {
                make_folders(file.to.parent_path(), undo);
                if (path_exists(file.to) && !same_file(file.from, file.to)) {
                    throw std::runtime_error("There is already a file at " + file.to.string());
                }
                if (file.in_place) {
                    rename_file(file.from, file.to, undo);
                    continue;
                }
                if (const auto unpacked = unpacker.path_of(file); !unpacked.empty()) {
                    std::error_code ec;
                    fs::rename(unpacked, file.to, ec);
                    if (ec) { // The folder is on another disk.
                        begin("Copying " + file.what, file.bytes);
                        copy_in(unpacked, file.to, undo, [&](std::uintmax_t bytes) {
                            state.step_done += bytes; // Unpacking already counted it overall.
                            advance(0);
                        });
                    } else {
                        undo.add([to = file.to] {
                            std::error_code undo_ec;
                            fs::remove(to, undo_ec);
                        });
                    }
                    continue;
                }
                begin((options.move_files ? "Moving " : "Copying ") + file.what, file.bytes);
                if (options.move_files) {
                    std::error_code ec;
                    fs::rename(file.from, file.to, ec);
                    if (!ec) {
                        undo.add([from = file.from, to = file.to] {
                            std::error_code undo_ec;
                            fs::rename(to, from, undo_ec);
                        });
                        advance(file.bytes);
                        continue;
                    }
                    // Another disk: copy, and delete the original once the game is in.
                    delete_after.push_back(file.from);
                }
                copy_in(file.from, file.to, undo, advance);
            }
            if (!plan.m3m_text.empty()) {
                write_text(plan.catalog_path, plan.m3m_text, undo);
            }
            add_to_manifest(plan, undo);
            // Last, because the scan ignores a game until it has one.
            const auto meta = meta_json_for(plan);
            if (!plan.old_meta_path.empty()) {
                rename_file(plan.old_meta_path, plan.meta_path, undo);
            }
            write_text(plan.meta_path, meta, undo);
            undo.commit();
            placed[i] = true;
        } catch (const Cancelled&) {
            report.cancelled = true;
            outcome.message = "Cancelled.";
        } catch (const std::exception& error) {
            outcome.message = error.what();
            // Count it as done, so the bar still reaches the end.
            state.bytes_done = done_before;
            for (const auto& file : plan.files) {
                state.bytes_done += work_for(file);
            }
        }
        if (placed[i]) {
            for (const auto& path : delete_after) {
                std::error_code ec;
                fs::remove(path, ec);
            }
        }
    }
    if (std::find(placed.begin(), placed.end(), true) == placed.end()) {
        return report;
    }

    // The scan is what adds them to the catalog, and what the host will see.
    state.current.clear();
    state.step = "Checking the catalog";
    state.step_done = state.step_total = 0;
    if (progress) {
        (void)progress(state); // Too late to cancel: the files are in place.
    }
    std::vector<CatalogScanIssue> issues;
    std::string scan_error;
    GameCatalog catalog;
    try {
        catalog = scan_game_catalog(
            options.rom_root,
            LibretroCoreRegistry::ubuntu_defaults(),
            meta_root_of(options),
            &issues);
    } catch (const std::exception& error) {
        scan_error = error.what();
    }
    GameMetaStore store;
    for (std::size_t i = 0; i < plans.size(); ++i) {
        if (!placed[i]) {
            continue;
        }
        const auto& plan = plans[i];
        auto& outcome = report.games[i];
        const auto row = store.find_by_content_path(plan.catalog_path.string());
        if (row && catalog.contains(row->game_id)) {
            outcome.ok = true;
            // An entry that already existed keeps its old play modes through a scan.
            GamePlayModesRecord modes;
            modes.game_id = row->game_id;
            modes.supports_singleplayer = plan.info.supports_singleplayer;
            modes.supports_multiplayer = plan.info.supports_multiplayer;
            modes.min_players = plan.info.min_players;
            modes.max_players = plan.info.max_players;
            modes.updated_at = row->updated_at;
            modes.source = row->source;
            (void)store.upsert_play_modes(modes);
            continue;
        }
        outcome.message = "The files are in the library, but the catalog did not pick them up";
        const auto issue = std::find_if(issues.begin(), issues.end(), [&](const auto& candidate) {
            return candidate.content_path.lexically_normal() == plan.catalog_path;
        });
        if (issue != issues.end()) {
            outcome.message += ": " + issue->message;
        } else if (!scan_error.empty()) {
            outcome.message += ", because the scan stopped: " + scan_error;
        }
        outcome.message += ".";
    }
    return report;
}

} // namespace archstreamer
