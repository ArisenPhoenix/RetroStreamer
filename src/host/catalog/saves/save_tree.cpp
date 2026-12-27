#include "host/catalog/saves/save_tree.hpp"

#include <algorithm>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>

namespace archstreamer::saves {
namespace {

namespace fs = std::filesystem;

fs::path sibling(const fs::path& directory, std::string_view suffix) {
    return directory.parent_path() / ("." + directory.filename().string() + std::string(suffix));
}

/** Copy into an empty directory. Also notices a save written to meanwhile. */
bool copy_tree(const fs::path& from, const SaveTree& files, const fs::path& to, std::error_code& ec) {
    fs::remove_all(to, ec);
    fs::create_directories(to, ec);
    for (const auto& [path, stamp] : files) {
        if (ec) {
            return false;
        }
        fs::create_directories((to / path).parent_path(), ec);
        if (!ec) {
            fs::copy_file(from / path, to / path, ec);
        }
        if (!ec) {
            fs::last_write_time(to / path, stamp.time, ec);
        }
        if (!ec && fs::last_write_time(from / path, ec) != stamp.time && !ec) {
            ec = std::make_error_code(std::errc::text_file_busy);
        }
    }
    if (!ec && read_tree(to) != files) {
        ec = std::make_error_code(std::errc::io_error);
    }
    return !ec;
}

bool failed(const fs::path& from, const fs::path& to, const fs::path& incoming, const std::error_code& why) {
    std::cerr << "saves: could not copy " << from << " to " << to << ": " << why.message() << '\n';
    std::error_code ignored;
    fs::remove_all(incoming, ignored);
    return false;
}

/** Move files between directories on one disk, stopping at the first failure. */
void move_files(const fs::path& from, const SaveTree& files, const fs::path& to, std::error_code& ec) {
    for (const auto& [path, stamp] : files) {
        fs::create_directories((to / path).parent_path(), ec);
        if (!ec) {
            fs::rename(from / path, to / path, ec);
        }
        if (ec) {
            return;
        }
    }
}

} // namespace

std::optional<SaveTree> read_tree(const fs::path& root) {
    SaveTree tree;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return ec ? std::nullopt : std::optional{tree};
    }
    fs::recursive_directory_iterator it(root, ec);
    for (; !ec && it != fs::recursive_directory_iterator{}; it.increment(ec)) {
        if (!it->is_regular_file(ec) || ec) {
            continue;
        }
        FileStamp stamp;
        stamp.size = it->file_size(ec);
        if (!ec) {
            stamp.time = it->last_write_time(ec);
        }
        if (ec) {
            break;
        }
        tree.emplace(it->path().lexically_relative(root), stamp);
    }
    return ec ? std::nullopt : std::optional{tree};
}

fs::file_time_type newest_file(const SaveTree& tree) {
    auto newest = fs::file_time_type::min();
    for (const auto& [path, stamp] : tree) {
        newest = std::max(newest, stamp.time);
    }
    return newest;
}

void recover_tree(const fs::path& directory) {
    std::error_code ec;
    const auto previous = sibling(directory, ".previous");
    if (!fs::exists(directory, ec) && !ec && fs::exists(previous, ec) && !ec) {
        fs::rename(previous, directory, ec);
    }
}

bool replace_tree(const fs::path& from, const SaveTree& files, const fs::path& to) {
    const auto incoming = sibling(to, ".incoming");
    const auto previous = sibling(to, ".previous");
    std::error_code ec;
    if (!copy_tree(from, files, incoming, ec)) {
        return failed(from, to, incoming, ec);
    }
    recover_tree(to);
    fs::remove_all(previous, ec);
    if (!ec && fs::exists(to, ec) && !ec) {
        fs::rename(to, previous, ec);
    }
    if (!ec) {
        fs::rename(incoming, to, ec);
    }
    if (ec) {
        recover_tree(to);
        return failed(from, to, incoming, ec);
    }
    fs::remove_all(previous, ec);
    return true;
}

void recover_files(const fs::path& directory) {
    const auto previous = directory / ".previous";
    const auto files = read_tree(previous);
    if (!files) {
        return;
    }
    std::error_code ec;
    for (const auto& [path, stamp] : *files) {
        if (!fs::exists(directory / path, ec)) {
            fs::create_directories((directory / path).parent_path(), ec);
            fs::rename(previous / path, directory / path, ec);
        }
    }
    if (!ec) {
        fs::remove_all(previous, ec);
    }
}

bool replace_files(
    const fs::path& from,
    const SaveTree& files,
    const fs::path& to,
    const SaveTree& old_files) {
    const auto incoming = to / ".incoming";
    const auto previous = to / ".previous";
    std::error_code ec;
    fs::create_directories(to, ec);
    if (!copy_tree(from, files, incoming, ec)) {
        return failed(from, to, incoming, ec);
    }
    fs::remove_all(previous, ec);
    if (!ec) {
        move_files(to, old_files, previous, ec);
    }
    if (!ec) {
        move_files(incoming, files, to, ec);
    }
    if (ec) {
        std::error_code ignored;
        for (const auto& [path, stamp] : files) {
            if (!old_files.contains(path) || fs::exists(previous / path, ignored)) {
                fs::remove(to / path, ignored);
            }
        }
        recover_files(to);
        return failed(from, to, incoming, ec);
    }
    fs::remove_all(incoming, ec);
    fs::remove_all(previous, ec);
    // Folders the old save had and the new one does not.
    for (const auto& [path, stamp] : old_files) {
        for (auto folder = path.parent_path(); !folder.empty(); folder = folder.parent_path()) {
            if (!fs::is_empty(to / folder, ec) || ec) {
                break;
            }
            fs::remove(to / folder, ec);
        }
    }
    return true;
}

} // namespace archstreamer::saves
