#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>

/**
 * Copying a save as a whole. The files of a save only fit each other, so a copy
 * either replaces everything or, on failure, leaves what was there.
 */
namespace archstreamer::saves {

struct FileStamp {
    std::uintmax_t size = 0;
    std::filesystem::file_time_type time{};

    bool operator==(const FileStamp&) const = default;
};

/** Every file of a save, by its path below the save's directory. */
using SaveTree = std::map<std::filesystem::path, FileStamp>;

/** All files below root; none if it does not exist. nullopt when it cannot be read. */
std::optional<SaveTree> read_tree(const std::filesystem::path& root);

/** When the save was last written to; the earliest possible time if it is empty. */
std::filesystem::file_time_type newest_file(const SaveTree& tree);

/** Make the directory `to` hold exactly these files of `from`. */
bool replace_tree(
    const std::filesystem::path& from,
    const SaveTree& files,
    const std::filesystem::path& to);

/** Finish a replace_tree that was cut off half-way. */
void recover_tree(const std::filesystem::path& directory);

/**
 * Same, in a directory that also holds other things: only the `old_files` make way,
 * everything else stays.
 */
bool replace_files(
    const std::filesystem::path& from,
    const SaveTree& files,
    const std::filesystem::path& to,
    const SaveTree& old_files);

/** Finish a replace_files that was cut off half-way. */
void recover_files(const std::filesystem::path& directory);

} // namespace archstreamer::saves
