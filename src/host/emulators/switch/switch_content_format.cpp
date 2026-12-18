#include "host/emulators/switch/switch_content_format.hpp"

#include <cctype>

namespace archstreamer {
namespace {

std::string lower_ext(const std::filesystem::path& path) {
    auto ext = path.extension().string();
    for (char& c : ext) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return ext;
}

} // namespace

bool is_compressed_switch_container(const std::filesystem::path& content) {
    const auto ext = lower_ext(content);
    return ext == ".nsz" || ext == ".xcz";
}

std::optional<std::string> ryujinx_unsupported_content_message(
    const std::filesystem::path& content,
    bool uses_m3m_map) {
    if (!is_compressed_switch_container(content)) {
        return std::nullopt;
    }
    const auto target = lower_ext(content) == ".xcz" ? std::string(".xci") : std::string(".nsp");
    std::string message =
        content.filename().string() + " is compressed (" + lower_ext(content) +
        "), which Ryujinx cannot open. Decompress it to " + target + " (nsz -D) and ";
    message += uses_m3m_map
        ? "point ROM= in the game's .m3m at the " + target + "."
        : "add it to the library in place of the " + lower_ext(content) + ".";
    return message;
}

} // namespace archstreamer
