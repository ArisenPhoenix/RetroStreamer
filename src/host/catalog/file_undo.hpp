#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

/** File changes that can be taken back, shared by game_import.cpp and disc_convert.cpp. */
namespace archstreamer::import_util {

/** Thrown to unwind when the user stops the work. */
struct Cancelled {};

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

bool same_file(const std::filesystem::path& a, const std::filesystem::path& b);

/** Size of every file under @folder. */
std::uintmax_t bytes_in(const std::filesystem::path& folder);

void make_folders(const std::filesystem::path& folder, Undo& undo);

void write_text(const std::filesystem::path& path, const std::string& text, Undo& undo);

void rename_file(const std::filesystem::path& from, const std::filesystem::path& to, Undo& undo);

/** Added to the name of an unfinished file, so the scan ignores it. */
inline constexpr const char* kPartSuffix = ".archstreamer-part";

/** Copy under a name the scan ignores, then give it its real one. */
void copy_in(
    const std::filesystem::path& from,
    const std::filesystem::path& to,
    Undo& undo,
    const std::function<void(std::uintmax_t)>& copied);

} // namespace archstreamer::import_util
