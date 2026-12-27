#include "file_undo.hpp"

#include "import_util.hpp"

#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <system_error>

namespace archstreamer::import_util {
namespace fs = std::filesystem;

bool same_file(const fs::path& a, const fs::path& b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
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

void copy_in(
    const fs::path& from,
    const fs::path& to,
    Undo& undo,
    const std::function<void(std::uintmax_t)>& copied) {
    auto part = to;
    part += kPartSuffix;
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

} // namespace archstreamer::import_util
