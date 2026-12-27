#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace archstreamer {

/** Reading and unpacking archives with the 7z program. */

/** .7z, .zip or .rar. */
bool is_archive_file(const std::filesystem::path& path);

/** A program on PATH or in ~/.local/bin, which a desktop launcher may leave out. */
std::optional<std::filesystem::path> find_program(const std::vector<std::string>& names);
std::optional<std::filesystem::path> find_7z();

struct ArchiveEntry {
    /** Path inside the archive. */
    std::string path;
    std::uintmax_t bytes = 0;
};

/** Files in the archive. Empty when it cannot be read, or needs a password. */
std::vector<ArchiveEntry> list_archive(const std::filesystem::path& archive);

/**
 * The first bytes of one file in it, after @skip others; fewer when it is shorter or
 * @timeout runs out. Skipping still unpacks what is skipped.
 */
std::string read_archive_file(
    const std::filesystem::path& archive,
    const std::string& entry,
    std::size_t max_bytes,
    std::chrono::milliseconds timeout,
    std::uintmax_t skip = 0);

/** Called a few times a second while a program runs. Return false to stop it. */
using ProgramPoll = std::function<bool()>;

/** Run a program with its output discarded. Its exit code, or -1 if stopped or not run. */
int run_program(const std::vector<std::string>& argv, const ProgramPoll& poll = {});

/** The same, passing on what the program writes to stderr as it arrives. */
int run_program(
    const std::vector<std::string>& argv,
    const ProgramPoll& poll,
    const std::function<void(std::string_view)>& on_stderr);

/** Unpack @entries, or everything when empty, keeping their folders under @dest. */
bool extract_archive(
    const std::filesystem::path& archive,
    const std::vector<std::string>& entries,
    const std::filesystem::path& dest,
    const ProgramPoll& poll = {});

} // namespace archstreamer
