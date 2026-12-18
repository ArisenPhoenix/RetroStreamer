#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace archstreamer {

/** .nsz / .xcz: zstd-compressed NSP / XCI. Ryujinx cannot open these. */
bool is_compressed_switch_container(const std::filesystem::path& content);

/**
 * Why Ryujinx cannot launch @content, or nullopt when it can. For compressed
 * files the message tells the user to decompress once and point ROM= in the
 * title's .m3m at the result (the game id comes from the .m3m, so saves/DLC stay).
 */
std::optional<std::string> ryujinx_unsupported_content_message(
    const std::filesystem::path& content,
    bool uses_m3m_map);

} // namespace archstreamer
